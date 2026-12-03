/**
 * @file GwTgScreens.cpp
 * @brief MSCB Smart Pole Gateway - Telegram Interactive UI Screen Builders
 */

#include "GwTelegramBot.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static inline void escapeMdText(const char *s, char *d, size_t n) {
  tgEscapeMdText(s, d, n);
}

void GwTelegramBot::appendPagedPoleRowsKb(String &kb, uint8_t startIndex,
                                          uint8_t pageSize, uint8_t total,
                                          const char *cbPrefix,
                                          bool withHealthEmoji) const {
  uint8_t count = 0;
  for (uint8_t i = startIndex; i < total && count < pageSize; i += 2) {
    const RegisteredPole *p1 = gwRegistry.getPoleByIndex(i);
    if (!p1)
      break;
    count++;
    char dName1[32];
    escapeJsonText((strlen(p1->displayName) > 0) ? p1->displayName : p1->stringId,
                   dName1, sizeof(dName1));
    const char *e1 = withHealthEmoji ? getPoleHealthEmoji(p1) : "";
    const char *sep1 = withHealthEmoji ? " " : "";

    const RegisteredPole *p2 = (i + 1 < total && count < pageSize)
                                   ? gwRegistry.getPoleByIndex(i + 1)
                                   : nullptr;
    if (p2)
      count++;

    char row[280];
    if (p2) {
      char dName2[32];
      escapeJsonText(
          (strlen(p2->displayName) > 0) ? p2->displayName : p2->stringId,
          dName2, sizeof(dName2));
      const char *e2 = withHealthEmoji ? getPoleHealthEmoji(p2) : "";
      snprintf(row, sizeof(row),
               "[{\"text\":\"📍 %s%s%s\",\"callback_data\":\"%s:%u\"},"
               "{\"text\":\"📍 %s%s%s\",\"callback_data\":\"%s:%u\"}],",
               dName1, sep1, e1, cbPrefix, (unsigned)p1->poleId, dName2, sep1,
               e2, cbPrefix, (unsigned)p2->poleId);
    } else {
      snprintf(row, sizeof(row),
               "[{\"text\":\"📍 %s%s%s\",\"callback_data\":\"%s:%u\"}],",
               dName1, sep1, e1, cbPrefix, (unsigned)p1->poleId);
    }
    kb += row;
  }
}

void GwTelegramBot::showMainMenu(int64_t chatId) {
  uint8_t aCount = gwRegistry.getActiveCount();
  uint8_t pCount = gwRegistry.getPendingCount();
  uint8_t subGwCount = 0;
  for (uint8_t i = 0; i < aCount; i++) {
    const RegisteredPole *rp = gwRegistry.getPoleByIndex(i);
    if (rp && countSubGwChildren(rp->poleId) > 0)
      subGwCount++;
  }
  char ssidEsc[64];
  escapeMdText(gwWifi.getActiveSsid(), ssidEsc, sizeof(ssidEsc));

  char buf[640];
  snprintf(
      buf, sizeof(buf),
      "⚡ *MSCB SMART POLE SYSTEM (R3.4)*\n"
      "🆔 Node: `%s` (0x%04X)\n"
      "📶 Wi-Fi: %s (`%s`, %d dBm) | LoRa: %s\n"
      "💡 Poles: %u/50 (`Sub-GWs: %u`) | Pending: %u | Revoked: %u\n"
      "🔒 Security: %s (Epoch %lu)\n"
      "Cmds: `/poles` `/subgateways` `/topology` `/feeders` `/alarms`",
      GW_STRING_ID, GW_NODE_ADDRESS,
      gwWifi.isConnected() ? "CONNECTED" : "OFFLINE", ssidEsc, gwWifi.getRssi(),
      gwRadio.isDetected() ? "YES (433.92MHz)" : "RADIO FAULT", aCount,
      subGwCount, pCount, gwRegistry.getRevokedCount(),
      cmdSecurity.isKeyProvisioned() ? "PROVISIONED" : "FAIL-CLOSED",
      (unsigned long)cmdSecurity.getActiveKeyEpoch());
  truncateUtf8Safe(buf, sizeof(buf));

  // Streamlined 6-Button Interactive Menu (Phase 3.3 required functions)
  char kb[640];
  snprintf(kb, sizeof(kb),
           "["
           "[{\"text\":\"📊 1. Dashboard\",\"callback_data\":\"MENU:DASH\"},"
           "{\"text\":\"💡 2. Pole Directory (%u)\",\"callback_data\":\"MENU:POLES:0\"}],"
           "[{\"text\":\"🌲 3. Sub-Gateways (%u)\",\"callback_data\":\"MENU:SUBGW:0\"},"
           "{\"text\":\"🔌 4. Feeder Control\",\"callback_data\":\"MENU:FDR:0\"}],"
           "[{\"text\":\"📋 5. Registrations (%u)\",\"callback_data\":\"MENU:REG:0\"},"
           "{\"text\":\"⚙️ 6. Settings\",\"callback_data\":\"MENU:CONFIG\"}]"
           "]",
           aCount, subGwCount, pCount);

  sendMessageWithKeyboard(chatId, buf, kb);
}

void GwTelegramBot::showDashboard(int64_t chatId) {
  char timeStr[48];
  gwSchedule.getIstTimeStr(timeStr, sizeof(timeStr));
  char ssidEsc[64];
  escapeMdText(gwWifi.getActiveSsid(), ssidEsc, sizeof(ssidEsc));

  uint8_t aCount = gwRegistry.getActiveCount();
  uint8_t subGwCount = 0;
  for (uint8_t i = 0; i < aCount; i++) {
    const RegisteredPole *rp = gwRegistry.getPoleByIndex(i);
    if (rp && countSubGwChildren(rp->poleId) > 0)
      subGwCount++;
  }

  char buf[1024];
  snprintf(
      buf, sizeof(buf),
      "📊 *MSCB GATEWAY STATUS & MESH OVERVIEW*\n"
      "• Firmware Version: %d.%d.%d (`%s`)\n"
      "• System Clock: `%s` | Uptime: %lu s\n"
      "• Free Heap DRAM: %u B | PSRAM: %u KB\n"
      "• `WIFI_CONNECTED`: %s (`%s`, %d dBm, `%s`)\n"
      "• `GATEWAY_LORA_DETECTED`: %s (RegVer: 0x%02X)\n"
      "• `GATEWAY_LORA_RX_READY`: %s | `TX_READY`: %s\n"
      "• LoRa Packets: TX %lu | RX %lu | CRC Err %lu\n"
      "• Mesh Valid: %lu | Invalid: %lu | HMAC Fail: %lu | Dup: %lu\n"
      "• Poles: %u / 50 (`Sub-GWs: %u`) | Pending: %u | Revoked: %u\n"
      "• Security: `%s` (Epoch %lu)\n"
      "• Production Relays: SAFE LOCKED\n"
      "----------",
      MSCB_FW_VERSION_MAJOR, MSCB_FW_VERSION_MINOR, MSCB_FW_VERSION_PATCH,
      MSCB_SYSTEM_CODENAME, timeStr, (unsigned long)(millis() / 1000),
      ESP.getFreeHeap(), psramFound() ? (ESP.getFreePsram() / 1024) : 0,
      gwWifi.isConnected() ? "YES" : "NO", ssidEsc, gwWifi.getRssi(),
      gwWifi.getLocalIp(),
      gwRadio.isDetected() ? "YES (SX1278 433.92MHz)" : "RADIO_FAULT",
      gwRadio.getVersionRegister(), gwRadio.isRxReady() ? "YES" : "NO",
      gwRadio.isTxReady() ? "YES" : "NO", (unsigned long)gwRadio.getPacketsTx(),
      (unsigned long)gwRadio.getPacketsRx(),
      (unsigned long)gwRadio.getCrcErrors(),
      (unsigned long)gwMesh.getValidPacketsCount(),
      (unsigned long)gwMesh.getInvalidPacketsCount(),
      (unsigned long)gwMesh.getHmacFailureCount(),
      (unsigned long)gwMesh.getDuplicatesSuppressed(), aCount, subGwCount,
      gwRegistry.getPendingCount(), gwRegistry.getRevokedCount(),
      cmdSecurity.isKeyProvisioned() ? "PROVISIONED" : "MISSING_FAIL_CLOSED",
      (unsigned long)cmdSecurity.getActiveKeyEpoch());
  truncateUtf8Safe(buf, sizeof(buf));

  const char *kb = "["
                   "[{\"text\":\"🗺️ Mesh "
                   "Topology\",\"callback_data\":\"MENU:TOPO:0\"},{\"text\":"
                   "\"🌲 Sub-Gateways\",\"callback_data\":\"MENU:SUBGW:0\"}],"
                   "[{\"text\":\"🔌 Feeder "
                   "Control\",\"callback_data\":\"MENU:FDR:0\"},{\"text\":\"⚡ "
                   "3-Phase Voltage\",\"callback_data\":\"MENU:VOLT:0\"}],"
                   "[{\"text\":\"🔄 "
                   "Refresh\",\"callback_data\":\"MENU:DASH\"},{\"text\":\"🔙 "
                   "Main Menu\",\"callback_data\":\"MENU:MAIN\"}]"
                   "]";
  sendMessageWithKeyboard(chatId, buf, kb);
}

void GwTelegramBot::showTopologyMenu(int64_t chatId, uint8_t page) {
  uint8_t total = gwRegistry.getActiveCount();
  if (total == 0) {
    const char *kb =
        "["
        "[{\"text\":\"📋 Check "
        "Registrations\",\"callback_data\":\"MENU:REG:0\"},{\"text\":\"🔙 Main "
        "Menu\",\"callback_data\":\"MENU:MAIN\"}]"
        "]";
    sendMessageWithKeyboard(
        chatId,
        "🗺️ *MESH NETWORK TOPOLOGY*\n"
        "👑 `MAIN GATEWAY (0x0001)`\n⚠️ No registered poles or Sub-Gateways "
        "yet.",
        kb);
    return;
  }

  // Build ordered hierarchical tree list (DFS over active registry indices,
  // cycle-safe)
  uint8_t orderIdx[GW_MAX_MANAGED_POLES];
  uint8_t orderDepth[GW_MAX_MANAGED_POLES];
  bool visited[GW_MAX_MANAGED_POLES];
  memset(visited, 0, sizeof(visited));
  uint8_t orderedCount = 0;

  struct TreeStackItem {
    uint16_t parentId;
    uint8_t depth;
    uint8_t nextScan;
  };
  TreeStackItem stack[GW_MESH_MAX_HOPS + 4];
  int sp = 0;
  stack[sp].parentId = MSCB_GATEWAY_NODE_ID;
  stack[sp].depth = 1;
  stack[sp].nextScan = 0;
  sp++;

  while (sp > 0 && orderedCount < total &&
         orderedCount < GW_MAX_MANAGED_POLES) {
    TreeStackItem &top = stack[sp - 1];
    bool pushed = false;
    while (top.nextScan < total) {
      uint8_t idx = top.nextScan++;
      if (visited[idx])
        continue;
      const RegisteredPole *rp = gwRegistry.getPoleByIndex(idx);
      if (!rp)
        continue;
      uint16_t effPar =
          (rp->primaryParent == 0) ? MSCB_GATEWAY_NODE_ID : rp->primaryParent;
      if (effPar == top.parentId) {
        visited[idx] = true;
        orderIdx[orderedCount] = idx;
        orderDepth[orderedCount] = top.depth;
        orderedCount++;
        if (sp < (int)(sizeof(stack) / sizeof(stack[0]))) {
          stack[sp].parentId = rp->poleId;
          stack[sp].depth = (uint8_t)(top.depth + 1);
          stack[sp].nextScan = 0;
          sp++;
        }
        pushed = true;
        break;
      }
    }
    if (!pushed)
      sp--;
  }

  // Append any disconnected / unresolved-parent nodes cleanly so nothing is
  // hidden
  uint8_t orphanStart = orderedCount;
  for (uint8_t i = 0; i < total && orderedCount < GW_MAX_MANAGED_POLES; i++) {
    if (!visited[i]) {
      orderIdx[orderedCount] = i;
      orderDepth[orderedCount] = 0; // Unlinked marker
      orderedCount++;
    }
  }

  uint8_t pageSize = 8;
  uint8_t totalPages = (orderedCount + pageSize - 1) / pageSize;
  if (totalPages == 0)
    totalPages = 1;
  if (page >= totalPages)
    page = totalPages - 1;
  uint8_t start = page * pageSize;

  uint8_t subGwTotal = 0;
  for (uint8_t i = 0; i < total; i++) {
    const RegisteredPole *rp = gwRegistry.getPoleByIndex(i);
    if (rp && countSubGwChildren(rp->poleId) > 0)
      subGwTotal++;
  }

  char buf[1600];
  snprintf(buf, sizeof(buf),
           "🗺️ *MESH NETWORK TOPOLOGY (Page %u/%u)*\n"
           "👑 *MAIN GATEWAY* (`0x0001` | Poles: %u | Sub-GWs: %u)\n",
           (unsigned)(page + 1), (unsigned)totalPages, (unsigned)total,
           (unsigned)subGwTotal);

  for (uint8_t pos = start; pos < orderedCount && pos < start + pageSize;
       pos++) {
    const RegisteredPole *rp = gwRegistry.getPoleByIndex(orderIdx[pos]);
    if (!rp)
      continue;
    uint8_t depth = orderDepth[pos];
    uint8_t children = countSubGwChildren(rp->poleId);
    char nameEsc[36];
    escapeMdText((strlen(rp->displayName) > 0) ? rp->displayName : rp->stringId,
                 nameEsc, sizeof(nameEsc));

    char indent[24] = "";
    if (depth == 0) {
      snprintf(indent, sizeof(indent), "⚠️ ");
    } else if (depth == 1) {
      snprintf(indent, sizeof(indent), "├─ ");
    } else if (depth == 2) {
      snprintf(indent, sizeof(indent), "│  └─ ");
    } else {
      snprintf(indent, sizeof(indent), "│     └─ ");
    }

    char line[160];
    snprintf(
        line, sizeof(line),
        "%s%s `0x%04X` *%s* [%s] | `%ddBm/%ddB` | Par:`0x%04X` Bkp:`0x%04X`\n",
        indent, getPoleHealthEmoji(rp), (unsigned)rp->poleId, nameEsc,
        (children > 0) ? "Sub-GW" : ((depth == 0) ? "Unlinked" : "Pole"),
        (int)rp->lastRssi, (int)rp->lastSnr, (unsigned)rp->primaryParent,
        (unsigned)rp->backupParent);
    if (children > 0) {
      char cTag[28];
      snprintf(cTag, sizeof(cTag), "   ↳ *Routing %u child%s*\n",
               (unsigned)children, (children == 1) ? "" : "ren");
      strncat(line, cTag, sizeof(line) - strlen(line) - 1);
    }
    strncat(buf, line, sizeof(buf) - strlen(buf) - 1);
  }
  (void)orphanStart;

  strncat(
      buf,
      "\n🟢 Online | 🟡 Suspected | 🔄 Recovering | 🚫 ViaParent | 🔴 Offline",
      sizeof(buf) - strlen(buf) - 1);

  String kb;
  kb.reserve(512);
  kb = "[";
  kb += "[{\"text\":\"🌲 Sub-Gateways\",\"callback_data\":\"MENU:SUBGW:0\"},";
  char refBtn[64];
  snprintf(refBtn, sizeof(refBtn),
           "{\"text\":\"🔄 Refresh\",\"callback_data\":\"MENU:TOPO:%u\"}],",
           (unsigned)page);
  kb += refBtn;
  tgAppendKbNavRow(kb, "MENU:TOPO", page, totalPages, "🌲 Change Parent",
                   "MENU:PAR:0", "🔙 Main Menu", "MENU:MAIN");

  sendMessageWithKeyboard(chatId, buf, kb.c_str());
}

void GwTelegramBot::showSubGatewaysMenu(int64_t chatId, uint8_t page) {
  uint8_t total = gwRegistry.getActiveCount();
  uint16_t subIds[GW_MAX_MANAGED_POLES];
  uint8_t subCounts[GW_MAX_MANAGED_POLES];
  uint8_t subTotal = 0;

  for (uint8_t i = 0; i < total && subTotal < GW_MAX_MANAGED_POLES; i++) {
    const RegisteredPole *rp = gwRegistry.getPoleByIndex(i);
    if (!rp)
      continue;
    uint8_t ch = countSubGwChildren(rp->poleId);
    if (ch > 0) {
      subIds[subTotal] = rp->poleId;
      subCounts[subTotal] = ch;
      subTotal++;
    }
  }

  if (subTotal == 0) {
    const char *kb =
        "["
        "[{\"text\":\"🗺️ Mesh "
        "Topology\",\"callback_data\":\"MENU:TOPO:0\"},{\"text\":\"🌲 Assign "
        "Parent\",\"callback_data\":\"MENU:PAR:0\"}],"
        "[{\"text\":\"🔙 Main Menu\",\"callback_data\":\"MENU:MAIN\"}]"
        "]";
    sendMessageWithKeyboard(
        chatId,
        "🌲 *SUB-GATEWAY NODES (MESH ROUTERS)*\n"
        "No registered poles are currently routing child nodes.\n"
        "Assign a pole under another Sub-Gateway via *Change Parent* or "
        "*Topology*.",
        kb);
    return;
  }

  uint8_t pageSize = 3;
  uint8_t totalPages = (subTotal + pageSize - 1) / pageSize;
  if (page >= totalPages)
    page = totalPages - 1;
  uint8_t start = page * pageSize;

  char buf[720];
  snprintf(buf, sizeof(buf),
           "🌲 *SUB-GATEWAYS — MESH ROUTERS (Page %u/%u)*\n"
           "Active Sub-Gateways: *%u*\n"
           "ℹ️ _Each Sub-Gateway routes children AND controls its own lighting "
           "relays independently._\n\n",
           (unsigned)(page + 1), (unsigned)totalPages, (unsigned)subTotal);

  String kb;
  kb.reserve(512);
  kb = "[";
  for (uint8_t i = start; i < subTotal && i < start + pageSize; i++) {
    const RegisteredPole *sg = gwRegistry.findPoleById(subIds[i]);
    if (!sg)
      continue;
    uint8_t onCnt = 0;
    for (uint8_t f = 0; f < 6; f++) {
      if (sg->feederStateMask & (1U << f))
        onCnt++;
    }
    char mdName[40], jName[28], line[150], row[160];
    const char *rawName =
        (strlen(sg->displayName) > 0) ? sg->displayName : sg->stringId;
    escapeMdText(rawName, mdName, sizeof(mdName));
    escapeJsonText(rawName, jName, sizeof(jName));
    snprintf(
        line, sizeof(line),
        "%s *%s* (`0x%04X`) — Children: *%u* | Relays: `%u/6 ON` | `%ddBm`\n",
        getPoleHealthEmoji(sg), mdName, (unsigned)sg->poleId,
        (unsigned)subCounts[i], (unsigned)onCnt, (int)sg->lastRssi);
    strncat(buf, line, sizeof(buf) - strlen(buf) - 1);

    snprintf(
        row, sizeof(row),
        "[{\"text\":\"🌲 %s (%uch) %s\",\"callback_data\":\"SUBGW_SEL:%u\"}],",
        jName, (unsigned)subCounts[i], getPoleHealthEmoji(sg),
        (unsigned)sg->poleId);
    kb += row;
  }

  tgAppendKbNavRow(kb, "MENU:SUBGW", page, totalPages, "🗺️ Topology",
                   "MENU:TOPO:0", "🔙 Main Menu", "MENU:MAIN");

  sendMessageWithKeyboard(chatId, buf, kb.c_str());
}

void GwTelegramBot::showSubGatewayDetail(int64_t chatId, uint16_t poleId) {
  RegisteredPole *sg = gwRegistry.findPoleById(poleId);
  if (!sg) {
    sendMessage(chatId, "❌ Sub-Gateway node not found in registry.");
    showSubGatewaysMenu(chatId, 0);
    return;
  }

  char nameEsc[64], parDesc[64];
  escapeMdText((strlen(sg->displayName) > 0) ? sg->displayName : sg->stringId,
               nameEsc, sizeof(nameEsc));
  formatParentLabel(sg->primaryParent, parDesc, sizeof(parDesc));

  char childLines[420] = "";
  uint8_t childCnt = 0;
  uint8_t total = gwRegistry.getActiveCount();
  for (uint8_t i = 0; i < total; i++) {
    const RegisteredPole *ch = gwRegistry.getPoleByIndex(i);
    if (!ch || ch->poleId == poleId || ch->primaryParent != poleId)
      continue;
    childCnt++;
    if (childCnt <= 6) {
      char chEsc[32], one[96];
      escapeMdText((strlen(ch->displayName) > 0) ? ch->displayName
                                                 : ch->stringId,
                   chEsc, sizeof(chEsc));
      snprintf(one, sizeof(one), "  • %s `0x%04X` *%s* (`%ddBm/%ddB`)\n",
               getPoleHealthEmoji(ch), (unsigned)ch->poleId, chEsc,
               (int)ch->lastRssi, (int)ch->lastSnr);
      strncat(childLines, one, sizeof(childLines) - strlen(childLines) - 1);
    }
  }
  if (childCnt == 0) {
    snprintf(childLines, sizeof(childLines),
             "  • No child poles currently attached (Leaf Pole)\n");
  }

  uint8_t onCnt = 0;
  for (uint8_t f = 0; f < 6; f++) {
    if (sg->feederStateMask & (1U << f))
      onCnt++;
  }
  char voltBuf[32];
  if (sg->voltageValid == MEAS_VALID && !isnan(sg->lastBusVoltage) &&
      sg->lastBusVoltage >= 0.0f) {
    snprintf(voltBuf, sizeof(voltBuf), "%0.1f VAC", sg->lastBusVoltage);
  } else {
    snprintf(voltBuf, sizeof(voltBuf), "SENSOR UNAVAILABLE");
  }

  uint8_t subtreeDesc =
      GwCommandTargetResolver::countSubtreeActiveDescendants(sg->poleId);
  char buf[1024];
  snprintf(buf, sizeof(buf),
           "🌲 *SUB-GATEWAY & POLE CONTROL*\n"
           "🆔 Node: *%s* (`POLE-%04d / 0x%04X`)\n"
           "📶 Health: *%s* | RF: `%ddBm` (SNR `%ddB`)\n\n"
           "🕸️ *1. MESH ROUTING ROLE:*\n"
           "• Uplink Parent: %s (Rank %u | Bkp `0x%04X`)\n"
           "• Direct Children: *%u* | Full Subtree Descendants: *%u*\n"
           "%s\n"
           "💡 *2. LOCAL PHYSICAL RELAYS (Independent):*\n"
           "• Bus Voltage: `%s` | Feeders Active: `%u/6` (`0x%02X`)\n"
           "ℹ️ _Local Relays affect ONLY this Sub-GW; Subtree controls this node "
           "+ all descendants._\n"
           "• Cmds: `/subgw_on %u` • `/subtree_on %u` • `/subtree_off %u`",
           nameEsc, (int)sg->poleId, (unsigned)sg->poleId,
           getPoleHealthLabel(sg), (int)sg->lastRssi, (int)sg->lastSnr, parDesc,
           (unsigned)sg->rank, (unsigned)sg->backupParent, (unsigned)childCnt,
           (unsigned)subtreeDesc, childLines, voltBuf, (unsigned)onCnt,
           (unsigned)sg->feederStateMask, (unsigned)sg->poleId,
           (unsigned)sg->poleId, (unsigned)sg->poleId);

  char kb[560];
  snprintf(kb, sizeof(kb),
           "["
           "[{\"text\":\"⚡ Sub-GW Relays ON\",\"callback_data\":\"SUBGW_CONF:%u:1\"},"
           "{\"text\":\"🛑 Sub-GW Relays OFF\",\"callback_data\":\"SUBGW_CONF:%u:0\"}],"
           "[{\"text\":\"🌳 Subtree ALL ON\",\"callback_data\":\"SUBTREE_CONF:%u:1\"},"
           "{\"text\":\"🛑 Subtree ALL OFF\",\"callback_data\":\"SUBTREE_CONF:%u:0\"}],"
           "[{\"text\":\"🔌 Feeders (F1-F6)\",\"callback_data\":\"P_FDRS:%u\"},"
           "{\"text\":\"🔙 Sub-Gateways\",\"callback_data\":\"MENU:SUBGW:0\"}]"
           "]",
           (unsigned)sg->poleId, (unsigned)sg->poleId, (unsigned)sg->poleId,
           (unsigned)sg->poleId, (unsigned)sg->poleId);
  sendMessageWithKeyboard(chatId, buf, kb);
}

void GwTelegramBot::showSubGatewayChildren(int64_t chatId, uint16_t poleId,
                                           uint8_t page) {
  RegisteredPole *sg = gwRegistry.findPoleById(poleId);
  if (!sg) {
    showSubGatewaysMenu(chatId, 0);
    return;
  }
  uint16_t childIds[GW_MAX_MANAGED_POLES];
  uint8_t chCnt = 0;
  uint8_t total = gwRegistry.getActiveCount();
  for (uint8_t i = 0; i < total && chCnt < GW_MAX_MANAGED_POLES; i++) {
    const RegisteredPole *ch = gwRegistry.getPoleByIndex(i);
    if (ch && ch->poleId != poleId && ch->primaryParent == poleId) {
      childIds[chCnt++] = ch->poleId;
    }
  }
  if (chCnt == 0) {
    sendMessage(chatId, "ℹ️ This node has no direct child poles.");
    showPoleDetail(chatId, poleId);
    return;
  }
  uint8_t pageSize = 3;
  uint8_t totalPages = (uint8_t)((chCnt + pageSize - 1) / pageSize);
  if (page >= totalPages) page = (uint8_t)(totalPages - 1);
  uint8_t startIdx = (uint8_t)(page * pageSize);

  char msg[260];
  snprintf(msg, sizeof(msg),
           "👥 *SUB-GW 0x%04X CHILDREN (%u, p.%u/%u)*\nTap a child pole:",
           (unsigned)poleId, (unsigned)chCnt, (unsigned)(page + 1),
           (unsigned)totalPages);

  GwTgKeyboardBuilder kb;
  kb.begin(512);
  for (uint8_t i = startIdx; i < chCnt && (i - startIdx) < pageSize; i++) {
    const RegisteredPole *ch = gwRegistry.findPoleById(childIds[i]);
    if (!ch) continue;
    char lbl[48], cb[24];
    uint8_t subCh = countSubGwChildren(ch->poleId);
    snprintf(lbl, sizeof(lbl), "%s 0x%04X %s%s", getPoleHealthEmoji(ch),
             (unsigned)ch->poleId, tgPoleDisplayName(ch),
             (subCh > 0) ? " [SubGW]" : "");
    snprintf(cb, sizeof(cb), (subCh > 0) ? "SUBGW_SEL:%u" : "P_SEL:%u",
             (unsigned)ch->poleId);
    kb.beginRow();
    kb.addButton(lbl, cb);
    kb.endRow();
  }
  char pfx[24], backCb[24];
  snprintf(pfx, sizeof(pfx), "SUBGW_CH:%u", (unsigned)poleId);
  snprintf(backCb, sizeof(backCb), "SUBGW_SEL:%u", (unsigned)poleId);
  kb.addPaginationRow(pfx, page, totalPages, nullptr, nullptr, "🔙 Sub-GW", backCb);
  kb.finish();
  sendMessageWithKeyboard(chatId, msg, kb.c_str());
}

void GwTelegramBot::showPolesMenu(int64_t chatId, uint8_t page) {
  uint8_t total = gwRegistry.getActiveCount();
  if (total == 0) {
    String text = "💡 *REGISTERED POLES DIRECTORY*\n"
                  "⚠️ No active Pole Nodes registered yet.\n\n"
                  "When poles transmit JOIN_REQ over LoRa mesh, they appear in "
                  "*Registrations* for one-click approval.";
    const char *kb = "[[{\"text\":\"📋 Check "
                     "Pending\",\"callback_data\":\"MENU:REG:0\"},{\"text\":"
                     "\"🔙 Main Menu\",\"callback_data\":\"MENU:MAIN\"}]]";
    sendMessageWithKeyboard(chatId, text.c_str(), kb);
    return;
  }

  // Strict maximum 6 buttons per menu:
  // Using pageSize = 3 ensures: 3 poles (at most 2 rows) + nav row (at most 3
  // buttons) = max 6 buttons
  uint8_t pageSize = 3;
  uint8_t totalPages = (total + pageSize - 1) / pageSize;
  if (page >= totalPages)
    page = totalPages - 1;
  uint8_t startIndex = page * pageSize;

  char buf[300];
  snprintf(buf, sizeof(buf),
           "💡 *ACTIVE FIELD POLES (Page %u of %u)*\n"
           "Total Active Nodes: %u / 50\n"
           "Tap any pole below to view detail, telemetry, or control feeders:",
           page + 1, totalPages, total);

  String kb;
  kb.reserve(512);
  kb = "[";
  appendPagedPoleRowsKb(kb, startIndex, pageSize, total, "P_SEL", true);

  // Navigation row: at most 3 buttons (Prev, Next, Main) -> max 3 + 3 = 6
  // buttons total
  tgAppendKbNavRow(kb, "MENU:POLES", page, totalPages, nullptr, nullptr,
                   "🔙 Main Menu", "MENU:MAIN");

  sendMessageWithKeyboard(chatId, buf, kb.c_str());
}

void GwTelegramBot::showPoleDetail(int64_t chatId, uint16_t poleId) {
  RegisteredPole *p = gwRegistry.findPoleById(poleId);
  if (!p) {
    sendMessage(chatId, "❌ Pole ID not found in active registry.");
    return;
  }

  const char *hStr = (p->status == POLE_STATUS_PENDING_ACK)
                         ? "⏳ APPROVED_WAITING_ACK"
                         : getPoleHealthLabel(p);

  char voltBuf[32];
  tgFormatVoltLabel(p, voltBuf, sizeof(voltBuf), "SENSOR UNAVAILABLE");

  const char *dNameRaw =
      (strlen(p->displayName) > 0) ? p->displayName : p->stringId;
  const char *locRaw =
      (strlen(p->location) > 0) ? p->location : "Unassigned Location";
  const char *areaRaw = (strlen(p->area) > 0) ? p->area : "None";
  const char *landmarkRaw = (strlen(p->landmark) > 0) ? p->landmark : "None";

  char dName[64], loc[96], area[64], landmark[64];
  escapeMdText(dNameRaw, dName, sizeof(dName));
  escapeMdText(locRaw, loc, sizeof(loc));
  escapeMdText(areaRaw, area, sizeof(area));
  escapeMdText(landmarkRaw, landmark, sizeof(landmark));

  char parentDesc[64];
  if (p->primaryParent == MSCB_GATEWAY_NODE_ID || p->primaryParent == 0) {
    snprintf(parentDesc, sizeof(parentDesc), "GATEWAY (0x0001)");
  } else {
    RegisteredPole *par = gwRegistry.findPoleById(p->primaryParent);
    if (par && strlen(par->displayName) > 0) {
      char parEsc[40];
      escapeMdText(par->displayName, parEsc, sizeof(parEsc));
      snprintf(parentDesc, sizeof(parentDesc), "%s (0x%04X)", parEsc,
               p->primaryParent);
    } else {
      snprintf(parentDesc, sizeof(parentDesc), "Sub-Gateway 0x%04X",
               p->primaryParent);
    }
  }

  char childrenBuf[160] = "None (Leaf)";
  uint8_t childCnt = 0;
  char childListTmp[160] = "";
  for (uint8_t ci = 0; ci < gwRegistry.getActiveCount(); ci++) {
    const RegisteredPole *ch = gwRegistry.getPoleByIndex(ci);
    if (!ch || ch->poleId == p->poleId || ch->primaryParent != p->poleId)
      continue;
    childCnt++;
    if (childCnt <= 6) {
      char cItem[40];
      snprintf(cItem, sizeof(cItem), "%s0x%04X", (childCnt > 1 ? ", " : ""),
               ch->poleId);
      strncat(childListTmp, cItem,
              sizeof(childListTmp) - strlen(childListTmp) - 1);
    }
  }
  if (childCnt > 0) {
    snprintf(childrenBuf, sizeof(childrenBuf), "Sub-Gateway (%u): `%s`%s",
             (unsigned)childCnt, childListTmp, (childCnt > 6 ? " ..." : ""));
  }

  char buf[1600];
  int len = snprintf(
      buf, sizeof(buf),
      "📍 *POLE DETAILS: %s (POLE-%04d)*\n"
      "🆔 Logical ID: `POLE-%04d (0x%04X)`\n"
      "🏷️ Display Name: *%s*\n"
      "📍 Location: *%s*\n"
      "🏙️ Area: *%s* | Landmark: *%s*\n"
      "📶 Health: *%s*\n"
      "📡 LoRa RF: `%d dBm` (SNR: `%d dB`)\n"
      "🌲 Mesh Parent: %s (Rank %u | Backup `0x%04X`)\n"
      "🌿 Mesh Role: %s\n"
      "⚡ Bus Voltage: *%s*\n"
      "🔌 *Individual Feeder Statuses:*\n",
      dName, p->poleId, p->poleId, p->poleId, dName, loc, area, landmark, hStr,
      p->lastRssi, p->lastSnr, parentDesc, p->rank, p->backupParent, childrenBuf,
      voltBuf);
  if (len < 0)
    len = 0;
  for (int f = 0; f < 6 && (size_t)len + 1 < sizeof(buf); f++) {
    uint8_t bit = (uint8_t)(1U << f);
    const char *aux = p->auxFeedbackValid
                          ? ((p->auxFeedbackMask & bit) ? "CLOSED" : "OPEN")
                          : "FEEDBACK NOT CONNECTED";
    const char *mcb = p->mcbStatusValid
                          ? ((p->mcbStatusMask & bit) ? "TRIP" : "OK")
                          : "SENSOR UNAVAILABLE";
    char fNameEsc[40];
    escapeMdText(getFeederName(p->poleId, (uint8_t)(f + 1)), fNameEsc,
                 sizeof(fNameEsc));
    int added = snprintf(
        buf + len, sizeof(buf) - (size_t)len,
        "• F%d: *%s* `[%s]` (Aux: %s | MCB: %s)\n", f + 1, fNameEsc,
        (p->feederStateMask & bit) ? "⚡ ON" : "⭕ OFF", aux, mcb);
    if (added > 0) {
      size_t rem = sizeof(buf) - 1 - (size_t)len;
      len += ((size_t)added < rem) ? added : (int)rem;
    }
  }
  strncat(
      buf,
      "Tap buttons below to control feeders or manage pole:",
      sizeof(buf) - strlen(buf) - 1);
  truncateUtf8Safe(buf, sizeof(buf));

  char kb[512];
  snprintf(kb, sizeof(kb),
           "["
           "[{\"text\":\"⚡ All Feeders "
           "ON\",\"callback_data\":\"P_ALL_ON_CONFIRM:%u\"},{\"text\":\"🛑 All "
           "Feeders OFF\",\"callback_data\":\"P_ALL_OFF_CONFIRM:%u\"}],"
           "[{\"text\":\"🔌 Feeder List "
           "(F1-F6)\",\"callback_data\":\"P_FDRS:%u\"},{\"text\":\"📈 Live "
           "Metrology\",\"callback_data\":\"MENU:VOLT:%u\"}],"
           "[{\"text\":\"🌲 Change "
           "Parent\",\"callback_data\":\"PAR_SEL:%u:0\"},{\"text\":\"🔙 Back "
           "to Poles\",\"callback_data\":\"MENU:POLES:0\"}]"
           "]",
           p->poleId, p->poleId, p->poleId, p->poleId, p->poleId);

  sendMessageWithKeyboard(chatId, buf, kb);
}

void GwTelegramBot::showPoleFeederList(int64_t chatId, uint16_t poleId,
                                       uint8_t page) {
  RegisteredPole *p = gwRegistry.findPoleById(poleId);
  if (!p) {
    sendMessage(chatId, "❌ Pole not found.");
    return;
  }
  const char *poleNameRaw =
      (strlen(p->displayName) > 0) ? p->displayName : p->stringId;
  char poleNameEsc[64];
  escapeMdText(poleNameRaw, poleNameEsc, sizeof(poleNameEsc));

  if (page > 1)
    page = 1;

  char buf[512];
  snprintf(buf, sizeof(buf),
           "🔌 *FEEDER SELECTOR: %s (0x%04X) [Page %u/2]*\n"
           "Select a feeder below to inspect physical status or switch "
           "individual power:",
           poleNameEsc, poleId, page + 1);
  truncateUtf8Safe(buf, sizeof(buf));

  String kb;
  kb.reserve(512);
  kb = "[";
  uint8_t startF = (page == 0) ? 1 : 5;
  uint8_t endF = (page == 0) ? 4 : 6;
  for (uint8_t f = startF; f <= endF; f += 2) {
    kb += "[";
    for (uint8_t k = 0; k < 2; k++) {
      uint8_t fid = (uint8_t)(f + k);
      char fJson[32], btnTxt[64], cb[24];
      escapeJsonText(getFeederName(poleId, fid), fJson, sizeof(fJson));
      snprintf(btnTxt, sizeof(btnTxt), "F%u: %s %s", (unsigned)fid, fJson,
               (p->feederStateMask & (1U << (fid - 1))) ? "⚡ON" : "⭕OFF");
      snprintf(cb, sizeof(cb), "FDR_VIEW:%u:%u", (unsigned)poleId,
               (unsigned)fid);
      tgAppendKbBtn(kb, btnTxt, cb, k == 0);
    }
    kb += "],";
  }
  kb += "[";
  char navCb[24], backCb[24];
  snprintf(navCb, sizeof(navCb), "P_FDRS:%u:%u", (unsigned)poleId,
           (unsigned)(page == 0 ? 1 : 0));
  snprintf(backCb, sizeof(backCb), "P_SEL:%u", (unsigned)poleId);
  tgAppendKbBtn(kb, page == 0 ? "Next ▶ (F5-F6)" : "◀ Prev (F1-F4)", navCb,
                true);
  tgAppendKbBtn(kb, "🔙 Back to Pole", backCb, false);
  kb += "]]";

  sendMessageWithKeyboard(chatId, buf, kb.c_str());
}

void GwTelegramBot::showFeederControlDetail(int64_t chatId, uint16_t poleId,
                                            uint8_t feederId) {
  if (feederId < 1 || feederId > 6)
    return;
  RegisteredPole *p = gwRegistry.findPoleById(poleId);
  if (!p) {
    sendMessage(chatId, "❌ Pole not found.");
    return;
  }
  uint8_t fBit = (1 << (feederId - 1));
  bool isCmdOn = (p->feederStateMask & fBit) != 0;
  bool isAuxClosed = (p->auxFeedbackMask & fBit) != 0;
  bool isMcbTrip = (p->mcbStatusMask & fBit) != 0;

  const char *auxDisp =
      p->auxFeedbackValid
          ? (isAuxClosed ? "✅ CLOSED" : "⭕ OPEN / DISCONNECTED")
          : "⚠️ FEEDBACK NOT CONNECTED";
  const char *mcbDisp = p->mcbStatusValid
                            ? (isMcbTrip ? "⚠️ TRIPPED" : "✅ HEALTHY")
                            : "⚠️ SENSOR UNAVAILABLE";

  char pNameEsc[64], strIdEsc[32], fNameEsc[48];
  escapeMdText((strlen(p->displayName) > 0) ? p->displayName : p->stringId,
               pNameEsc, sizeof(pNameEsc));
  escapeMdText(p->stringId, strIdEsc, sizeof(strIdEsc));
  escapeMdText(getFeederName(poleId, feederId), fNameEsc, sizeof(fNameEsc));

  char buf[512];
  snprintf(buf, sizeof(buf),
           "🔌 *FEEDER CONTROL: %s | F%u*\n"
           "📍 *Pole:* %s (0x%04X)\n"
           "🏷️ *Feeder Name:* *%s*\n"
           "• Relay Commanded: *%s*\n"
           "• Contactor Feedback: *%s*\n"
           "• MCB Switch: *%s*\n"
           "Tap an action button below to operate:",
           pNameEsc, feederId, strIdEsc, poleId, fNameEsc,
           isCmdOn ? "⚡ ENERGIZED (ON)" : "⭕ DE-ENERGIZED (OFF)", auxDisp,
           mcbDisp);

  char kb[384];
  snprintf(kb, sizeof(kb),
           "["
           "[{\"text\":\"⚡ Turn ON "
           "(Confirm)\",\"callback_data\":\"F_CONF_ON:%u:%u\"},{\"text\":\"🛑 "
           "Turn OFF\",\"callback_data\":\"F_OFF:%u:%u\"}],"
           "[{\"text\":\"🔄 "
           "Refresh\",\"callback_data\":\"FDR_VIEW:%u:%u\"},{\"text\":\"🔙 "
           "Back to Feeders\",\"callback_data\":\"P_FDRS:%u\"}]"
           "]",
           poleId, feederId, poleId, feederId, poleId, feederId, poleId);

  sendMessageWithKeyboard(chatId, buf, kb);
}

void GwTelegramBot::showVoltageDashboard(int64_t chatId, uint16_t poleId) {
  uint8_t total = gwRegistry.getActiveCount();
  RegisteredPole *p = nullptr;
  if (poleId != 0) {
    p = gwRegistry.findPoleById(poleId);
  }
  if (!p && total > 0) {
    p = (RegisteredPole *)gwRegistry.getPoleByIndex(0);
  }

  // If no poles registered:
  if (!p) {
    char buf[384];
    snprintf(buf, sizeof(buf),
             "⚡ *3-PHASE VOLTAGE & METROLOGY*\n"
             "• Phase R/Y/B (L1/L2/L3-N): `UNAVAILABLE` (No Active Poles)\n"
             "• Line-to-Line / Freq: `UNAVAILABLE`\n"
             "*(Live ADC channels shown automatically once poles report.)*");
    truncateUtf8Safe(buf, sizeof(buf));
    const char *kb =
        "["
        "[{\"text\":\"🔄 "
        "Refresh\",\"callback_data\":\"MENU:VOLT:0\"},{\"text\":\"🔌 Feeder "
        "Control\",\"callback_data\":\"MENU:FDR:0\"}],"
        "[{\"text\":\"🔙 Main Menu\",\"callback_data\":\"MENU:MAIN\"}]"
        "]";
    sendMessageWithKeyboard(chatId, buf, kb);
    return;
  }

  // Real metrology display (Strictly zero synthetic or derived numbers)
  GwExtendedMetrology ext;
  bool hasExt = gwRegistry.getExtendedMetrology(p->poleId, ext);
  bool hasVr = (hasExt && (ext.voltageValidMask & 0x01) != 0 &&
                !isnan(ext.busVoltageR) && ext.busVoltageR >= 0.0f);
  bool hasVy = (hasExt && (ext.voltageValidMask & 0x02) != 0 &&
                !isnan(ext.busVoltageY) && ext.busVoltageY >= 0.0f);
  bool hasVb = (hasExt && (ext.voltageValidMask & 0x04) != 0 &&
                !isnan(ext.busVoltageB) && ext.busVoltageB >= 0.0f);
  float vrVal = hasVr ? ext.busVoltageR : p->lastBusVoltage;
  if (!hasVr && p->voltageValid == MEAS_VALID && !isnan(p->lastBusVoltage) &&
      p->lastBusVoltage >= 0.0f) {
    hasVr = true;
  }

  char vrStr[40], vyStr[40], vbStr[40], vllStr[40], freqStr[40];
  if (hasVr) {
    snprintf(vrStr, sizeof(vrStr), "%0.1f VAC `[LIVE]`", vrVal);
  } else {
    snprintf(vrStr, sizeof(vrStr), "UNAVAILABLE `[ADC Not Connected]`");
  }
  if (hasVy) {
    snprintf(vyStr, sizeof(vyStr), "%0.1f VAC `[LIVE]`", ext.busVoltageY);
  } else {
    snprintf(vyStr, sizeof(vyStr), "UNAVAILABLE `[AFE Ch 02 Pending]`");
  }
  if (hasVb) {
    snprintf(vbStr, sizeof(vbStr), "%0.1f VAC `[LIVE]`", ext.busVoltageB);
  } else {
    snprintf(vbStr, sizeof(vbStr), "UNAVAILABLE `[AFE Ch 03 Pending]`");
  }
  if (hasVr && hasVy && hasVb) {
    float avgVln = (vrVal + ext.busVoltageY + ext.busVoltageB) / 3.0f;
    snprintf(vllStr, sizeof(vllStr), "%0.1f VAC `[3-Phase]`",
             avgVln * 1.73205f);
  } else {
    snprintf(vllStr, sizeof(vllStr), "UNAVAILABLE `[3-Phase Unverified]`");
  }
  if (hasExt && !isnan(ext.frequencyHz) && ext.frequencyHz > 0.0f) {
    snprintf(freqStr, sizeof(freqStr), "`%0.2f Hz [LIVE]`", ext.frequencyHz);
  } else {
    snprintf(freqStr, sizeof(freqStr), "`UNAVAILABLE (Pending Bench Cert)`");
  }

  char fCurStr[MSCB_FEEDERS_PER_POLE][32];
  for (uint8_t fi = 0; fi < MSCB_FEEDERS_PER_POLE; fi++) {
    if (hasExt && (ext.feederCurrentValidMask & (1U << fi)) != 0 &&
        !isnan(ext.feederCurrentA[fi]) && ext.feederCurrentA[fi] >= 0.0f) {
      snprintf(fCurStr[fi], sizeof(fCurStr[fi]), "`%0.2f A [LIVE]`",
               ext.feederCurrentA[fi]);
    } else {
      snprintf(fCurStr[fi], sizeof(fCurStr[fi]),
               "`UNAVAILABLE (No CT Hardware)`");
    }
  }

  char dName[64], loc[96];
  escapeMdText((strlen(p->displayName) > 0) ? p->displayName : p->stringId,
               dName, sizeof(dName));
  escapeMdText((strlen(p->location) > 0) ? p->location : "Unassigned Location",
               loc, sizeof(loc));

  char buf[1280];
  int len = snprintf(
      buf, sizeof(buf),
      "⚡ *3-PHASE VOLTAGE & METROLOGY DASHBOARD*\n"
      "📍 *Target Pole:* `%s` (0x%04X)\n"
      "🏢 *Location:* %s\n"
      "📊 *Frequency:* %s\n\n"
      "🔴 *Phase R (L1-N):* %s\n"
      "🟡 *Phase Y (L2-N):* %s\n"
      "🔵 *Phase B (L3-N):* %s\n"
      "⚡ *Line-to-Line:* %s\n"
      "🔌 *Feeder Load Currents (CT Metrology):*\n",
      dName, p->poleId, loc, freqStr, vrStr, vyStr, vbStr, vllStr);
  if (len < 0)
    len = 0;
  for (uint8_t fi = 0;
       fi < MSCB_FEEDERS_PER_POLE && (size_t)len + 1 < sizeof(buf); fi++) {
    int added = snprintf(
        buf + len, sizeof(buf) - (size_t)len, "• F%u (%s): %s | %s\n",
        (unsigned)(fi + 1), getFeederName(p->poleId, (uint8_t)(fi + 1)),
        (p->feederStateMask & (1U << fi)) ? "⚡ ON" : "⭕ OFF", fCurStr[fi]);
    if (added > 0) {
      size_t rem = sizeof(buf) - 1 - (size_t)len;
      len += ((size_t)added < rem) ? added : (int)rem;
    }
  }
  strncat(buf, "----------", sizeof(buf) - strlen(buf) - 1);
  truncateUtf8Safe(buf, sizeof(buf));

  char kb[512];
  snprintf(kb, sizeof(kb),
           "["
           "[{\"text\":\"🔄 "
           "Refresh\",\"callback_data\":\"MENU:VOLT:%u\"},{\"text\":\"🔌 "
           "Control Feeders\",\"callback_data\":\"P_SEL:%u\"}],"
           "[{\"text\":\"◀ Prev "
           "Pole\",\"callback_data\":\"VOLT_PREV:%u\"},{\"text\":\"Next Pole "
           "▶\",\"callback_data\":\"VOLT_NEXT:%u\"}],"
           "[{\"text\":\"🔙 Main Menu\",\"callback_data\":\"MENU:MAIN\"}]"
           "]",
           p->poleId, p->poleId, p->poleId, p->poleId);

  sendMessageWithKeyboard(chatId, buf, kb);
}

void GwTelegramBot::showFeederPoleSelectMenu(int64_t chatId, uint8_t page) {
  uint8_t total = gwRegistry.getActiveCount();
  if (total == 0) {
    String text = "🔌 *FEEDER CONTROL DASHBOARD*\n"
                  "⚠️ No active Pole Nodes registered yet.\n\n"
                  "When poles connect to the LoRa mesh, their individual "
                  "feeders can be controlled directly here.";
    const char *kb =
        "[[{\"text\":\"📋 Check "
        "Registrations\",\"callback_data\":\"MENU:REG:0\"},{\"text\":\"🔙 Main "
        "Menu\",\"callback_data\":\"MENU:MAIN\"}]]";
    sendMessageWithKeyboard(chatId, text.c_str(), kb);
    return;
  }

  // Max 6 buttons: up to 2 poles on Row 1 + Feeder Circuits button on Row 2 +
  // up to 3 nav buttons on Row 3
  uint8_t pageSize = 2;
  uint8_t totalPages = (total + pageSize - 1) / pageSize;
  if (page >= totalPages)
    page = totalPages - 1;
  uint8_t startIndex = page * pageSize;

  char buf[360];
  snprintf(buf, sizeof(buf),
           "🔌 *FEEDER CONTROL (Page %u of %u)*\n"
           "• Tap a *Pole* below to switch its individual `F1..F6` relays.\n"
           "• Or open *Feeder Circuits* to switch `F1..F6` logically across "
           "all active poles:",
           page + 1, totalPages);

  String kb;
  kb.reserve(512);
  kb = "[";
  appendPagedPoleRowsKb(kb, startIndex, pageSize, total, "F_SEL", true);

  kb += "[{\"text\":\"🌐 Feeder Circuits (F1-F6 Grid)\",\"callback_data\":\"MENU:FGRP:0\"}";
  if (!(page > 0 && (page + 1 < totalPages))) {
    kb += ",{\"text\":\"⚡ Grid ALL / Emer.\",\"callback_data\":\"MENU:ALLCTRL\"}";
  }
  kb += "],";
  tgAppendKbNavRow(kb, "F_PAGE", page, totalPages, nullptr, nullptr,
                   "🔙 Main Menu", "MENU:MAIN");

  sendMessageWithKeyboard(chatId, buf, kb.c_str());
}

void GwTelegramBot::showGridAllControlMenu(int64_t chatId) {
  uint8_t activeCnt = 0, pendingCnt = 0;
  uint8_t total = gwRegistry.getActiveCount();
  for (uint8_t i = 0; i < total; i++) {
    const RegisteredPole *p = gwRegistry.getPoleByIndex(i);
    if (!p) continue;
    if (p->status == POLE_STATUS_ACTIVE) activeCnt++;
    else if (p->status == POLE_STATUS_PENDING_ACK) pendingCnt++;
  }
  char buf[340];
  snprintf(buf, sizeof(buf),
           "🌐 *GRID-WIDE & EMERGENCY CONTROL*\n"
           "Eligible Active Poles: *%u* | Pending Handshake: *%u*\n"
           "All switching uses the authoritative Command Engine with real ACK "
           "verification.",
           (unsigned)activeCnt, (unsigned)pendingCnt);
  const char *kb =
      "["
      "[{\"text\":\"⚡ Network ALL ON\",\"callback_data\":\"ALL:CONFIRM:1\"},"
      "{\"text\":\"🔴 Network ALL OFF\",\"callback_data\":\"ALL:CONFIRM:0\"}],"
      "[{\"text\":\"🛑 EMERGENCY ALL OFF\",\"callback_data\":\"EMERG:CONF\"},"
      "{\"text\":\"⏰ Schedules\",\"callback_data\":\"MENU:SCHED:0\"}],"
      "[{\"text\":\"🔙 Feeder Control\",\"callback_data\":\"MENU:FDR:0\"},"
      "{\"text\":\"🏠 Main Menu\",\"callback_data\":\"MENU:MAIN\"}]"
      "]";
  sendMessageWithKeyboard(chatId, buf, kb);
}

void GwTelegramBot::showEmergencyOffConfirm(int64_t chatId) {
  GwCommandRequest req;
  gwInitCommandRequest(req, CMD_TARGET_EMERGENCY_OFF, 0, 0, MSCB_FEEDER_MASK_ALL, 0,
                       chatId, "EMERG");
  GwResolvedTargets res;
  GwCommandTargetResolver::resolve(req, res);

  char buf[320];
  snprintf(buf, sizeof(buf),
           "🛑 *CONFIRM EMERGENCY ALL-OFF*\n"
           "This preempts any active ON batch and immediately broadcasts high-priority "
           "OFF to *%u* active pole(s) (skipped pending: %u).",
           (unsigned)res.count, (unsigned)res.skippedPendingCount);
  sendActionConfirmCard(chatId, "EMERG:EXEC", buf, "🛑 YES, EMERGENCY OFF",
                        "MENU:ALLCTRL");
}

void GwTelegramBot::showPoleManageMenu(int64_t chatId, uint16_t poleId) {
  RegisteredPole *p = gwRegistry.findPoleById(poleId);
  if (!p) {
    showPolesMenu(chatId, 0);
    return;
  }
  char pName[48];
  escapeMdText(tgPoleDisplayName(p), pName, sizeof(pName));
  char buf[260];
  snprintf(buf, sizeof(buf),
           "🔧 *MANAGE POLE %s (`0x%04X`)*\n"
           "Choose diagnostics, parent route, or lifecycle action:",
           pName, (unsigned)poleId);
  char kb[440];
  snprintf(kb, sizeof(kb),
           "["
           "[{\"text\":\"📶 Ping Pole\",\"callback_data\":\"PING_POLE:%u\"},"
           "{\"text\":\"🌲 Change Parent\",\"callback_data\":\"PAR_SEL:%u:0\"}],"
           "[{\"text\":\"🗑️ Remove / Revoke\",\"callback_data\":\"DEL_PROMPT:%u\"},"
           "{\"text\":\"🔙 Back to Pole\",\"callback_data\":\"P_SEL:%u\"}]"
           "]",
           (unsigned)poleId, (unsigned)poleId, (unsigned)poleId, (unsigned)poleId);
  sendMessageWithKeyboard(chatId, buf, kb);
}

void GwTelegramBot::showFeederDashboard(int64_t chatId, uint16_t poleId) {
  if (poleId == 0) {
    showFeederPoleSelectMenu(chatId, 0);
    return;
  }
  showPoleFeederList(chatId, poleId, 0);
}

void GwTelegramBot::showFeederGroupsMenu(int64_t chatId, uint8_t page) {
  uint8_t totalPoles = gwRegistry.getActiveCount();
  if (totalPoles == 0) {
    const char *kb =
        "[[{\"text\":\"📋 Check "
        "Registrations\",\"callback_data\":\"MENU:REG:0\"},{\"text\":\"🔙 Main "
        "Menu\",\"callback_data\":\"MENU:MAIN\"}]]";
    sendMessageWithKeyboard(
        chatId,
        "🌐 *LOGICAL FEEDER CIRCUITS (F1-F6)*\n"
        "⚠️ No active poles registered yet.",
        kb);
    return;
  }
  if (page > 1)
    page = 1;

  uint8_t onCounts[6] = {0};
  for (uint8_t i = 0; i < totalPoles; i++) {
    const RegisteredPole *rp = gwRegistry.getPoleByIndex(i);
    if (!rp)
      continue;
    for (uint8_t f = 0; f < 6; f++) {
      if (rp->feederStateMask & (1U << f))
        onCounts[f]++;
    }
  }

  char buf[540];
  snprintf(buf, sizeof(buf),
           "🌐 *LOGICAL FEEDER CIRCUITS (F1-F6 GRID) [Page %u/2]*\n"
           "A *Feeder Circuit* controls channel `F<n>` logically across all "
           "*%u* active poles.\n"
           "• F1: `%u/%u ON` | F2: `%u/%u ON` | F3: `%u/%u ON`\n"
           "• F4: `%u/%u ON` | F5: `%u/%u ON` | F6: `%u/%u ON`\n"
           "Tap a Feeder Circuit below to switch ON/OFF grid-wide:",
           (unsigned)(page + 1), (unsigned)totalPoles, onCounts[0], totalPoles,
           onCounts[1], totalPoles, onCounts[2], totalPoles, onCounts[3],
           totalPoles, onCounts[4], totalPoles, onCounts[5], totalPoles);

  char kb[512];
  if (page == 0) {
    snprintf(kb, sizeof(kb),
             "["
             "[{\"text\":\"🌐 F1 Circuit "
             "(%u/%u)\",\"callback_data\":\"FDR_GRP_VIEW:1\"},{\"text\":\"🌐 "
             "F2 Circuit (%u/%u)\",\"callback_data\":\"FDR_GRP_VIEW:2\"}],"
             "[{\"text\":\"🌐 F3 Circuit "
             "(%u/%u)\",\"callback_data\":\"FDR_GRP_VIEW:3\"},{\"text\":\"🌐 "
             "F4 Circuit (%u/%u)\",\"callback_data\":\"FDR_GRP_VIEW:4\"}],"
             "[{\"text\":\"Next ▶ "
             "(F5-F6)\",\"callback_data\":\"MENU:FGRP:1\"},{\"text\":\"🔙 "
             "Per-Pole Feeders\",\"callback_data\":\"MENU:FDR:0\"}]"
             "]",
             onCounts[0], totalPoles, onCounts[1], totalPoles, onCounts[2],
             totalPoles, onCounts[3], totalPoles);
  } else {
    snprintf(kb, sizeof(kb),
             "["
             "[{\"text\":\"🌐 F5 Circuit "
             "(%u/%u)\",\"callback_data\":\"FDR_GRP_VIEW:5\"},{\"text\":\"🌐 "
             "F6 Circuit (%u/%u)\",\"callback_data\":\"FDR_GRP_VIEW:6\"}],"
             "[{\"text\":\"◀ Prev "
             "(F1-F4)\",\"callback_data\":\"MENU:FGRP:0\"},{\"text\":\"🔙 "
             "Per-Pole Feeders\",\"callback_data\":\"MENU:FDR:0\"}]"
             "]",
             onCounts[4], totalPoles, onCounts[5], totalPoles);
  }
  sendMessageWithKeyboard(chatId, buf, kb);
}

void GwTelegramBot::showFeederGroupDetail(int64_t chatId, uint8_t feederId) {
  if (feederId < 1 || feederId > 6) {
    showFeederGroupsMenu(chatId, 0);
    return;
  }
  uint8_t totalPoles = gwRegistry.getActiveCount();
  uint8_t onCnt = 0;
  char listLines[420] = "";
  uint8_t bit = (uint8_t)(1U << (feederId - 1));
  for (uint8_t i = 0; i < totalPoles; i++) {
    const RegisteredPole *rp = gwRegistry.getPoleByIndex(i);
    if (!rp)
      continue;
    bool isOn = (rp->feederStateMask & bit) != 0;
    if (isOn)
      onCnt++;
    if (i < 6) {
      char pName[28], one[84];
      escapeMdText((strlen(rp->displayName) > 0) ? rp->displayName
                                                 : rp->stringId,
                   pName, sizeof(pName));
      snprintf(one, sizeof(one), "• %s *%s* (`0x%04X`): %s\n",
               getPoleHealthEmoji(rp), pName, (unsigned)rp->poleId,
               isOn ? "⚡ ON" : "⭕ OFF");
      strncat(listLines, one, sizeof(listLines) - strlen(listLines) - 1);
    }
  }
  if (totalPoles == 0) {
    snprintf(listLines, sizeof(listLines), "• No active poles registered.\n");
  }

  char buf[720];
  snprintf(buf, sizeof(buf),
           "🌐 *FEEDER CIRCUIT F%u (ALL ACTIVE POLES)*\n"
           "💡 *Energized:* `%u / %u` poles\n"
           "%s"
           "%s",
           (unsigned)feederId, (unsigned)onCnt, (unsigned)totalPoles, listLines,
           (totalPoles > 6) ? "• _(more poles in Poles Directory)_\n" : "");

  char kb[360];
  snprintf(kb, sizeof(kb),
           "["
           "[{\"text\":\"⚡ Circuit F%u ON "
           "(All)\",\"callback_data\":\"FDR_GRP_CONF:%u:1\"},{\"text\":\"🛑 "
           "Circuit F%u OFF (All)\",\"callback_data\":\"FDR_GRP_CONF:%u:0\"}],"
           "[{\"text\":\"🔄 "
           "Refresh\",\"callback_data\":\"FDR_GRP_VIEW:%u\"},{\"text\":\"🔙 "
           "Circuits Menu\",\"callback_data\":\"MENU:FGRP:0\"}]"
           "]",
           (unsigned)feederId, (unsigned)feederId, (unsigned)feederId,
           (unsigned)feederId, (unsigned)feederId);
  sendMessageWithKeyboard(chatId, buf, kb);
}

void GwTelegramBot::showRegistrationsMenu(int64_t chatId, uint8_t page) {
  uint8_t pCount = gwRegistry.getPendingCount();
  if (pCount == 0) {
    uint8_t rejMac[6] = {0};
    char rejReason[32] = {0};
    uint32_t rejTs = 0;
    gwRegistry.getLastJoinRejectInfo(rejMac, rejReason, sizeof(rejReason),
                                     rejTs);
    char extraLine[160] = "";
    if (rejTs > 0 && strcmp(rejReason, "NONE") != 0) {
      snprintf(
          extraLine, sizeof(extraLine),
          "\n\n⚠️ *Last Rejected JOIN:* `%02X:%02X:%02X:%02X:%02X:%02X` (%s)",
          rejMac[0], rejMac[1], rejMac[2], rejMac[3], rejMac[4], rejMac[5],
          rejReason);
    }
    char emptyBuf[512];
    snprintf(emptyBuf, sizeof(emptyBuf),
             "📋 *PENDING POLE REGISTRATIONS*\n"
             "✅ *All Clear!* No pending pole join requests.\n"
             "Radio: %s | Key: %s (Epoch %lu)%s",
             gwRadio.isDetected() ? "RX_READY" : "RADIO_FAULT",
             cmdSecurity.isKeyProvisioned() ? "PROVISIONED" : "MISSING",
             (unsigned long)cmdSecurity.getActiveKeyEpoch(), extraLine);
    const char *kb =
        "[[{\"text\":\"🔄 "
        "Refresh\",\"callback_data\":\"MENU:REG:0\"},{\"text\":\"🚫 Revoked "
        "List\",\"callback_data\":\"MENU:REVOKED\"}], [{\"text\":\"🔙 Main "
        "Menu\",\"callback_data\":\"MENU:MAIN\"}]]";
    sendMessageWithKeyboard(chatId, emptyBuf, kb);
    return;
  }

  // Focused 1 pending pole per page so all 6 Phase-6 actions stay within <= 6
  // buttons!
  if (page >= pCount)
    page = pCount - 1;
  const PendingRegistration *p = gwRegistry.getPendingByIndex(page);
  if (!p) {
    showMainMenu(chatId);
    return;
  }

  char macHex[13];
  tgFormatMacHex12(p->mac, macHex);

  char draftNameEsc[64], draftLocEsc[96];
  escapeMdText(strlen(p->draftDisplayName) > 0 ? p->draftDisplayName
                                               : "Unconfigured",
               draftNameEsc, sizeof(draftNameEsc));
  escapeMdText(strlen(p->draftLocation) > 0 ? p->draftLocation : "Unconfigured",
               draftLocEsc, sizeof(draftLocEsc));

  char buf[700];
  snprintf(buf, sizeof(buf),
           "📋 *PENDING POLE REGISTRATIONS (%u of %u)*\n"
           "• MAC: `%02X:%02X:%02X:%02X:%02X:%02X`\n"
           "• Firmware: v%u.%u\n"
           "• Signal: RSSI %d dBm | SNR %d dB\n"
           "• Requested Parent: `0x%04X` (1st Hop `0x%04X`)\n"
           "• First Detected: %lu s | Last Req: %lu s (#%u)\n"
           "• Registration State: `PENDING_APPROVAL`\n"
           "• Draft Name: *%s* | Loc: *%s*",
           page + 1, pCount, p->mac[0], p->mac[1], p->mac[2], p->mac[3],
           p->mac[4], p->mac[5], p->firmwareVersion / 10,
           p->firmwareVersion % 10, p->rssi, p->snr, p->requestedParent,
           p->firstHopAddress, (unsigned long)p->firstSeenTimestamp,
           (unsigned long)p->requestTimestamp, (unsigned)p->requestCount,
           draftNameEsc, draftLocEsc);

  String kb = "[";
  char row1[256];
  snprintf(row1, sizeof(row1),
           "[{\"text\":\"📝 Register "
           "Pole\",\"callback_data\":\"REG:WIZ:%s\"},{\"text\":\"✅ "
           "Approve\",\"callback_data\":\"REG:APP:%s\"}],",
           macHex, macHex);
  kb += row1;
  char row2[256];
  snprintf(row2, sizeof(row2),
           "[{\"text\":\"🔍 "
           "Details\",\"callback_data\":\"REG:DET:%s\"},{\"text\":\"❌ "
           "Reject\",\"callback_data\":\"REG:REJ:%s\"}],",
           macHex, macHex);
  kb += row2;

  kb += "[";
  if (pCount > 1) {
    uint8_t nextPg = (page + 1 < pCount) ? (uint8_t)(page + 1) : 0;
    char navBtn[96];
    snprintf(navBtn, sizeof(navBtn),
             "{\"text\":\"▶ Next (%u/%u)\",\"callback_data\":\"MENU:REG:%u\"},",
             nextPg + 1, pCount, nextPg);
    kb += navBtn;
  } else {
    kb += "{\"text\":\"🔄 Refresh\",\"callback_data\":\"MENU:REG:0\"},";
  }
  kb += "{\"text\":\"🔙 Back to Main Menu\",\"callback_data\":\"MENU:MAIN\"}]]";

  sendMessageWithKeyboard(chatId, buf, kb.c_str());
}

void GwTelegramBot::showPendingDetails(int64_t chatId, const uint8_t mac[6]) {
  PendingRegistration *p = gwRegistry.getPendingByMac(mac);
  if (!p) {
    sendMessage(chatId, "❌ Pending pole registration not found.");
    showRegistrationsMenu(chatId, 0);
    return;
  }
  char macHex[13];
  tgFormatMacHex12(mac, macHex);

  char gpsStr[48] = "None";
  if (p->draftHasGps) {
    snprintf(gpsStr, sizeof(gpsStr), "%.5f, %.5f", p->draftLatitude,
             p->draftLongitude);
  }

  char dNameEsc[64], dLocEsc[96], dAreaEsc[64], dLandEsc[64];
  escapeMdText(strlen(p->draftDisplayName) > 0 ? p->draftDisplayName : "None",
               dNameEsc, sizeof(dNameEsc));
  escapeMdText(strlen(p->draftLocation) > 0 ? p->draftLocation : "None",
               dLocEsc, sizeof(dLocEsc));
  escapeMdText(strlen(p->draftArea) > 0 ? p->draftArea : "None", dAreaEsc,
               sizeof(dAreaEsc));
  escapeMdText(strlen(p->draftLandmark) > 0 ? p->draftLandmark : "None",
               dLandEsc, sizeof(dLandEsc));

  char buf[720];
  snprintf(buf, sizeof(buf),
           "🔍 *PENDING POLE DETAILS*\n"
           "• MAC Address: `%02X:%02X:%02X:%02X:%02X:%02X`\n"
           "• Firmware: v%u.%u\n"
           "• RSSI / SNR: %d dBm / %d dB\n"
           "• Requested Parent: `0x%04X` (1st Hop `0x%04X`)\n"
           "• Session / Nonce: `0x%08lX` / `%lu`\n"
           "• First Seen: %lu s | Last Req: %lu s (Count: %u)\n"
           "• State: `DISCOVERED -> PENDING_APPROVAL`\n"
           "• Draft Name: *%s*\n"
           "• Draft Location: *%s*\n"
           "• Area/Landmark: %s / %s | GPS: %s",
           mac[0], mac[1], mac[2], mac[3], mac[4], mac[5],
           p->firmwareVersion / 10, p->firmwareVersion % 10, p->rssi, p->snr,
           p->requestedParent, p->firstHopAddress,
           (unsigned long)p->sessionToken, (unsigned long)p->lastReqNonce,
           (unsigned long)p->firstSeenTimestamp,
           (unsigned long)p->requestTimestamp, (unsigned)p->requestCount,
           dNameEsc, dLocEsc, dAreaEsc, dLandEsc, gpsStr);

  char kb[360];
  snprintf(kb, sizeof(kb),
           "["
           "[{\"text\":\"📝 Register "
           "Pole\",\"callback_data\":\"REG:WIZ:%s\"},{\"text\":\"✅ "
           "Approve\",\"callback_data\":\"REG:APP:%s\"}],"
           "[{\"text\":\"❌ "
           "Reject\",\"callback_data\":\"REG:REJ:%s\"},{\"text\":\"🔙 "
           "Back\",\"callback_data\":\"MENU:REG:0\"}]"
           "]",
           macHex, macHex, macHex);
  sendMessageWithKeyboard(chatId, buf, kb);
}


void GwTelegramBot::showWizardPrompt(int64_t chatId, const uint8_t mac[6]) {
  if (respondIfAlreadyRegisteredOrRevoked(chatId, mac, true)) {
    return;
  }
  PendingRegistration *p = gwRegistry.getPendingByMac(mac);
  if (!p) {
    if (activeWizard.active && memcmp(activeWizard.mac, mac, 6) == 0) {
      resetActiveWizard();
    }
    sendMessage(chatId,
                "❌ Pending pole registration record not found or expired.");
    showRegistrationsMenu(chatId, 0);
    return;
  }

  char macHex[13];
  tgFormatMacHex12(mac, macHex);

  char text[1024];
  String kb = "[";

  if (p->wizardStep == 1 || strlen(p->draftDisplayName) == 0) {
    p->wizardStep = 1;
    snprintf(text, sizeof(text),
             "📝 *Registration Wizard — Step 1/4 (Name)*\n"
             "MAC: `%02X:%02X:%02X:%02X:%02X:%02X` (%ddBm/%ddB)\n"
             "Send Display Name or `/reg_name <name>`",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5], p->rssi, p->snr);
    kb += "[{\"text\":\"❌ Cancel\",\"callback_data\":\"REG:CANCEL\"}]]";
  } else if (p->wizardStep == 2 || strlen(p->draftLocation) == 0) {
    p->wizardStep = 2;
    char dNameEsc[64];
    escapeMdText(p->draftDisplayName, dNameEsc, sizeof(dNameEsc));
    snprintf(text, sizeof(text),
             "📍 *Registration Wizard — Step 2/4 (Location)*\n"
             "MAC: `%02X:%02X:%02X:%02X:%02X:%02X` | Name: *%s*\n"
             "Send Installation Location or `/reg_loc <loc>`",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5], dNameEsc);
    kb += "[{\"text\":\"❌ Cancel\",\"callback_data\":\"REG:CANCEL\"}]]";
  } else if (p->wizardStep == 3) {
    char dNameEsc[64], dLocEsc[96], sugParStr[64], curParStr[64];
    escapeMdText(p->draftDisplayName, dNameEsc, sizeof(dNameEsc));
    escapeMdText(p->draftLocation, dLocEsc, sizeof(dLocEsc));
    uint16_t suggestedPar =
        gwRegistry.isValidEligibleParent(p->requestedParent, 0)
            ? p->requestedParent
            : (gwRegistry.isValidEligibleParent(p->firstHopAddress, 0)
                   ? p->firstHopAddress
                   : MSCB_GATEWAY_NODE_ID);
    formatParentLabel(suggestedPar, sugParStr, sizeof(sugParStr));
    if (p->draftSelectedParent != 0) {
      formatParentLabel(p->draftSelectedParent, curParStr, sizeof(curParStr));
    } else {
      snprintf(curParStr, sizeof(curParStr), "Auto (%s)", sugParStr);
    }

    snprintf(text, sizeof(text),
             "🌲 *Registration Wizard — Step 3/4 (Parent)*\n"
             "Name: *%s* | Loc: *%s*\n"
             "Detected: `%s` | Selected: *%s*\n"
             "Opt: `/reg_parent <id|auto|gw>` `/reg_area <a|l>` `/reg_gps <lat> <lon>` `/reg_f <1-6> <n>`",
             dNameEsc, dLocEsc, sugParStr, curParStr);

    char gwBtn[128];
    snprintf(gwBtn, sizeof(gwBtn),
             "[{\"text\":\"🌐 Main Gateway "
             "(0x0001)\",\"callback_data\":\"REG:PAR:%s:1\"}],",
             macHex);
    kb += gwBtn;

    // Include up to 2 eligible ACTIVE Sub-Gateways (each row holds 1..2
    // buttons, <= 6 total)
    uint8_t totalP = gwRegistry.getActiveCount();
    uint8_t subShown = 0;
    for (uint8_t i = 0; i < totalP && subShown < 2; i++) {
      const RegisteredPole *sub = gwRegistry.getPoleByIndex(i);
      if (!sub || sub->status != POLE_STATUS_ACTIVE ||
          sub->rank >= GW_MESH_MAX_HOPS)
        continue;
      char subName[24];
      escapeJsonText(strlen(sub->displayName) > 0 ? sub->displayName
                                                  : sub->stringId,
                     subName, sizeof(subName));
      char subBtn[144];
      snprintf(subBtn, sizeof(subBtn),
               "[{\"text\":\"🌲 Sub-GW %s "
               "(0x%04X)\",\"callback_data\":\"REG:PAR:%s:%u\"}],",
               subName, (unsigned)sub->poleId, macHex, (unsigned)sub->poleId);
      kb += subBtn;
      subShown++;
    }

    char skipBtn[140];
    snprintf(skipBtn, sizeof(skipBtn),
             "[{\"text\":\"➡️ Continue to "
             "Review\",\"callback_data\":\"REG:SKIP:%s\"},{\"text\":\"❌ "
             "Cancel\",\"callback_data\":\"REG:CANCEL\"}]]",
             macHex);
    kb += skipBtn;
  } else {
    // Review card (Step 4)
    p->wizardStep = 4;
    char fNames[256] = "";
    for (uint8_t f = 0; f < 6; f++) {
      char fBuf[64];
      char fnEsc[48];
      const char *fnRaw = (strlen(p->draftFeederNames[f]) > 0)
                              ? p->draftFeederNames[f]
                              : "Default";
      escapeMdText(fnRaw, fnEsc, sizeof(fnEsc));
      snprintf(fBuf, sizeof(fBuf), "• F%u: %s\n", f + 1, fnEsc);
      strncat(fNames, fBuf, sizeof(fNames) - strlen(fNames) - 1);
    }
    char gpsLine[48] = "None";
    if (p->draftHasGps) {
      snprintf(gpsLine, sizeof(gpsLine), "%.5f, %.5f", p->draftLatitude,
               p->draftLongitude);
    }
    char dNameEsc[64], dLocEsc[96], dAreaEsc[64], dLandEsc[64], parLine[64];
    escapeMdText(p->draftDisplayName, dNameEsc, sizeof(dNameEsc));
    escapeMdText(p->draftLocation, dLocEsc, sizeof(dLocEsc));
    escapeMdText(strlen(p->draftArea) > 0 ? p->draftArea : "None", dAreaEsc,
                 sizeof(dAreaEsc));
    escapeMdText(strlen(p->draftLandmark) > 0 ? p->draftLandmark : "None",
                 dLandEsc, sizeof(dLandEsc));

    uint16_t effPar =
        (p->draftSelectedParent != 0)
            ? p->draftSelectedParent
            : (gwRegistry.isValidEligibleParent(p->requestedParent, 0)
                   ? p->requestedParent
                   : (gwRegistry.isValidEligibleParent(p->firstHopAddress, 0)
                          ? p->firstHopAddress
                          : MSCB_GATEWAY_NODE_ID));
    char parName[48];
    formatParentLabel(effPar, parName, sizeof(parName));
    snprintf(parLine, sizeof(parLine), "%s%s", parName,
             (p->draftSelectedParent != 0) ? " (Selected)" : " (Auto)");

    snprintf(text, sizeof(text),
             "📋 *POLE REGISTRATION REVIEW CARD (4/4)*\n"
             "MAC: `%02X:%02X:%02X:%02X:%02X:%02X`\n"
             "Name: *%s* | Loc: *%s*\n"
             "Parent: *%s*\n"
             "Area/Landmark: *%s* / *%s* | GPS: *%s*\n"
             "Feeders:\n%sConfirm to send approval:",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5], dNameEsc, dLocEsc,
             parLine, dAreaEsc, dLandEsc, gpsLine, fNames);

    char confirmBtn[240];
    snprintf(confirmBtn, sizeof(confirmBtn),
             "[{\"text\":\"✅ CONFIRM & "
             "APPROVE\",\"callback_data\":\"REG:CONFIRM:%s\"}],"
             "[{\"text\":\"🌲 Change "
             "Parent\",\"callback_data\":\"REG:PARMENU:%s\"},{\"text\":\"❌ "
             "Cancel\",\"callback_data\":\"REG:CANCEL\"}]]",
             macHex, macHex);
    kb += confirmBtn;
  }

  sendMessageWithKeyboard(chatId, text, kb.c_str());
}

void GwTelegramBot::showApprovedPoleCard(int64_t chatId, uint16_t poleId,
                                         const char *displayName,
                                         const char *location,
                                         uint16_t parentId, bool txOk,
                                         const uint8_t mac[6]) {
  char nameEsc[64], locEsc[96], parentStr[64];
  escapeMdText(displayName ? displayName : "Pole", nameEsc, sizeof(nameEsc));
  escapeMdText(location ? location : "Assigned", locEsc, sizeof(locEsc));
  formatParentLabel(parentId, parentStr, sizeof(parentStr));

  const RegisteredPole *rp = gwRegistry.findPoleById(poleId);
  const uint8_t *useMac = mac ? mac : (rp ? rp->mac : nullptr);
  char macHex[13] = {0};
  if (useMac && mscbIsValidMac(useMac, false)) {
    tgFormatMacHex12(useMac, macHex);
  }

  char buf[460];
  snprintf(
      buf, sizeof(buf),
      "⏳ *POLE %s*\n"
      "🆔 Assigned ID: `POLE-%04d (0x%04X)`\n"
      "🏷️ Display Name: *%s*\n"
      "📍 Location: *%s*\n"
      "🌲 Uplink Parent: %s\n"
      "📶 State: `PENDING_HANDSHAKE_ACK`\n"
      "%s",
      txOk ? "APPROVED — AWAITING HANDSHAKE"
           : "APPROVED (RADIO BUSY — RETRYING)",
      (int)poleId, (unsigned)poleId, nameEsc, locEsc, parentStr,
      txOk ? "LoRa approval dispatched. Registration will only confirm ACTIVE "
             "after field pole acceptance & first authenticated heartbeat."
           : "Provisional entry saved. Gateway will retry LoRa approval over "
             "mesh; node is not confirmed ACTIVE yet.");

  char kb[360];
  if (strlen(macHex) == 12) {
    snprintf(kb, sizeof(kb),
             "["
             "[{\"text\":\"📍 Open Pole "
             "Control\",\"callback_data\":\"P_SEL:%u\"},{\"text\":\"🔄 Re-send "
             "Approval\",\"callback_data\":\"REG:RETRY:%s\"}],"
             "[{\"text\":\"📋 Pending "
             "Queue\",\"callback_data\":\"MENU:REG:0\"},{\"text\":\"🔙 Main "
             "Menu\",\"callback_data\":\"MENU:MAIN\"}]"
             "]",
             (unsigned)poleId, macHex);
  } else {
    snprintf(kb, sizeof(kb),
             "["
             "[{\"text\":\"📍 Open Pole "
             "Control\",\"callback_data\":\"P_SEL:%u\"},{\"text\":\"📋 Pending "
             "Queue\",\"callback_data\":\"MENU:REG:0\"}],"
             "[{\"text\":\"🔙 Main Menu\",\"callback_data\":\"MENU:MAIN\"}]"
             "]",
             (unsigned)poleId);
  }
  sendMessageWithKeyboard(chatId, buf, kb);
}

void GwTelegramBot::buildDownPoleControlKeyboard(uint16_t poleId, char *outKb,
                                                 size_t maxLen) const {
  if (!outKb || maxLen == 0)
    return;
  snprintf(outKb, maxLen,
           "["
           "[{\"text\":\"🔍 Inspect "
           "Pole\",\"callback_data\":\"P_SEL:%u\"},{\"text\":\"📡 Ping "
           "Pole\",\"callback_data\":\"PING_POLE:%u\"}],"
           "[{\"text\":\"🎛️ Online "
           "Feeders\",\"callback_data\":\"MENU:FDR:0\"},{\"text\":\"🛑 Pole "
           "All OFF\",\"callback_data\":\"P_ALL_OFF_CONFIRM:%u\"}],"
           "[{\"text\":\"⚡ Network ALL "
           "ON\",\"callback_data\":\"ALL:CONFIRM:1\"},{\"text\":\"🚨 Network "
           "ALL OFF\",\"callback_data\":\"ALL:CONFIRM:0\"}]"
           "]",
           (unsigned)poleId, (unsigned)poleId, (unsigned)poleId);
}

void GwTelegramBot::showParentReassignPoleSelect(int64_t chatId, uint8_t page) {
  uint8_t total = gwRegistry.getActiveCount();
  if (total == 0) {
    const char *kb =
        "[[{\"text\":\"🔙 Main Menu\",\"callback_data\":\"MENU:MAIN\"}]]";
    sendMessageWithKeyboard(
        chatId,
        "🌲 *CHANGE UPLINK PARENT*\n⚠️ No registered "
        "poles available.",
        kb);
    return;
  }

  uint8_t pageSize = 3;
  uint8_t totalPages = (total + pageSize - 1) / pageSize;
  if (page >= totalPages)
    page = totalPages - 1;
  uint8_t startIdx = page * pageSize;

  char buf[260];
  snprintf(buf, sizeof(buf),
           "🌲 *CHANGE UPLINK PARENT (Page %u of %u)*\n"
           "Select a registered pole to reassign its Gateway-authorized uplink "
           "parent:",
           page + 1, totalPages);

  String kb = "[";
  uint8_t shown = 0;
  for (uint8_t i = startIdx; i < total && shown < pageSize; i++) {
    const RegisteredPole *p = gwRegistry.getPoleByIndex(i);
    if (!p)
      break;
    shown++;
    char nameEsc[36], row[160];
    escapeJsonText((strlen(p->displayName) > 0) ? p->displayName : p->stringId,
                   nameEsc, sizeof(nameEsc));
    snprintf(row, sizeof(row),
             "[{\"text\":\"🌲 %s (0x%04X | "
             "Par:0x%04X)\",\"callback_data\":\"PAR_SEL:%u:0\"}],",
             nameEsc, (unsigned)p->poleId, (unsigned)p->primaryParent,
             (unsigned)p->poleId);
    kb += row;
  }

  tgAppendKbNavRow(kb, "MENU:PAR", page, totalPages, nullptr, nullptr,
                   "🔙 Main Menu", "MENU:MAIN");

  sendMessageWithKeyboard(chatId, buf, kb.c_str());
}

void GwTelegramBot::showParentReassignMenu(int64_t chatId, uint16_t poleId,
                                           uint8_t page) {
  RegisteredPole *p = gwRegistry.findPoleById(poleId);
  if (!p) {
    sendMessage(chatId, "❌ Pole not found.");
    return;
  }

  uint16_t candidates[GW_MAX_MANAGED_POLES + 1];
  uint8_t candCount = 0;
  candidates[candCount++] = MSCB_GATEWAY_NODE_ID;
  uint8_t total = gwRegistry.getActiveCount();
  for (uint8_t i = 0; i < total && candCount < (GW_MAX_MANAGED_POLES + 1);
       i++) {
    const RegisteredPole *sub = gwRegistry.getPoleByIndex(i);
    if (!sub)
      continue;
    if (gwRegistry.isValidEligibleParent(sub->poleId, poleId)) {
      uint8_t candRank = (uint8_t)(sub->rank + 1);
      if (candRank + gwRegistry.getSubtreeMaxDepth(poleId) <=
          MSCB_DEFAULT_MAX_HOPS) {
        candidates[candCount++] = sub->poleId;
      }
    }
  }

  uint8_t pageSize = 3;
  uint8_t totalPages = (candCount + pageSize - 1) / pageSize;
  if (totalPages == 0)
    totalPages = 1;
  if (page >= totalPages)
    page = totalPages - 1;
  uint8_t startIdx = page * pageSize;

  char dName[64], curPar[64];
  escapeMdText((strlen(p->displayName) > 0) ? p->displayName : p->stringId,
               dName, sizeof(dName));
  formatParentLabel(p->primaryParent, curPar, sizeof(curPar));

  char buf[380];
  snprintf(buf, sizeof(buf),
           "🌲 *PARENT REASSIGNMENT: %s* (Page %u/%u)\n"
           "🆔 Node ID: `POLE-%04d (0x%04X)` (Identity Preserved)\n"
           "🔗 Current Parent: *%s* (Rank %u)\n\n"
           "Tap an authorized non-cyclic parent node below:",
           dName, page + 1, totalPages, (int)p->poleId, (unsigned)p->poleId,
           curPar, (unsigned)p->rank);

  String kb = "[";
  for (uint8_t i = startIdx; i < candCount && i < startIdx + pageSize; i++) {
    uint16_t cid = candidates[i];
    char lbl[48], row[150];
    if (cid == MSCB_GATEWAY_NODE_ID) {
      snprintf(lbl, sizeof(lbl), "🌐 Main Gateway (0x0001)");
    } else {
      const RegisteredPole *cp = gwRegistry.getPoleByIndex(0);
      (void)cp;
      RegisteredPole *candPole = gwRegistry.findActivePoleById(cid);
      char cName[24];
      escapeJsonText((candPole && strlen(candPole->displayName) > 0)
                         ? candPole->displayName
                         : "Sub-GW",
                     cName, sizeof(cName));
      snprintf(lbl, sizeof(lbl), "🌲 %s (0x%04X)", cName, (unsigned)cid);
    }
    if (cid == p->primaryParent) {
      strncat(lbl, " ✓", sizeof(lbl) - strlen(lbl) - 1);
    }
    snprintf(row, sizeof(row),
             "[{\"text\":\"%s\",\"callback_data\":\"PAR_SET:%u:%u\"}],", lbl,
             (unsigned)poleId, (unsigned)cid);
    kb += row;
  }

  char navPrefix[24], backCb[24];
  snprintf(navPrefix, sizeof(navPrefix), "PAR_SEL:%u", (unsigned)poleId);
  snprintf(backCb, sizeof(backCb), "P_SEL:%u", (unsigned)poleId);
  tgAppendKbNavRow(kb, navPrefix, page, totalPages, nullptr, nullptr,
                   "🔙 Back to Pole", backCb);

  sendMessageWithKeyboard(chatId, buf, kb.c_str());
}

void GwTelegramBot::showDeleteMenu(int64_t chatId, uint8_t page) {
  uint8_t total = gwRegistry.getActiveCount();
  if (total == 0) {
    const char *kb =
        "[[{\"text\":\"🚫 Revocation List\",\"callback_data\":\"MENU:REVOKED\"},"
        "{\"text\":\"🔙 Main Menu\",\"callback_data\":\"MENU:MAIN\"}]]";
    sendMessageWithKeyboard(
        chatId,
        "🗑️ *POLE REMOVAL & REVOCATION*\n"
        "⚠️ No poles registered.",
        kb);
    return;
  }
  uint8_t pageSize = 3;
  uint8_t totalPages = (uint8_t)((total + pageSize - 1) / pageSize);
  if (page >= totalPages) page = (uint8_t)(totalPages - 1);
  uint8_t startIdx = (uint8_t)(page * pageSize);

  char msg[260];
  snprintf(msg, sizeof(msg),
           "🗑️ *SELECT POLE TO DETACH OR REVOKE (p.%u/%u)*\n"
           "Two-step confirmation is required before modifying registry state.",
           (unsigned)(page + 1), (unsigned)totalPages);

  GwTgKeyboardBuilder kb;
  kb.begin(512);
  for (uint8_t i = startIdx; i < total && (i - startIdx) < pageSize; i++) {
    const RegisteredPole *p = gwRegistry.getPoleByIndex(i);
    if (!p) continue;
    char lbl[48], cb[24];
    snprintf(lbl, sizeof(lbl), "🗑️ 0x%04X %s", (unsigned)p->poleId,
             tgPoleDisplayName(p));
    snprintf(cb, sizeof(cb), "DEL_PROMPT:%u", (unsigned)p->poleId);
    kb.beginRow();
    kb.addButton(lbl, cb);
    kb.endRow();
  }
  kb.addPaginationRow("MENU:DEL", page, totalPages, "🚫 Revoked", "MENU:REVOKED",
                      "🔙 Settings", "MENU:CONFIG");
  kb.finish();
  sendMessageWithKeyboard(chatId, msg, kb.c_str());
}

void GwTelegramBot::showDeleteModeChoice(int64_t chatId, uint16_t poleId) {
  RegisteredPole *p = gwRegistry.findPoleById(poleId);
  if (!p) {
    showDeleteMenu(chatId, 0);
    return;
  }
  char pName[48], macStr[18];
  escapeMdText(tgPoleDisplayName(p), pName, sizeof(pName));
  tgFormatMacColon(p->mac, macStr);
  uint8_t childCnt = countSubGwChildren(poleId);

  char msg[440];
  snprintf(msg, sizeof(msg),
           "⚠️ *REMOVE OR REVOKE POLE %s (`0x%04X`)*\n"
           "MAC: `%s` | Routed Children: *%u*\n\n"
           "• *Detach (Temporary)*: clears registration cleanly so node may re-join later.\n"
           "• *Permanent Revoke*: clears registration AND blacklists MAC until restored.",
           pName, (unsigned)poleId, macStr, (unsigned)childCnt);

  char kb[440];
  snprintf(kb, sizeof(kb),
           "["
           "[{\"text\":\"📤 Detach Temporarily\",\"callback_data\":\"REM_PROMPT:%u\"},"
           "{\"text\":\"⛔ Permanent Revoke\",\"callback_data\":\"REV_PROMPT:%u\"}],"
           "[{\"text\":\"🌲 Change Parent\",\"callback_data\":\"PAR_SEL:%u:0\"},"
           "{\"text\":\"🔙 Back\",\"callback_data\":\"MENU:DEL:0\"}]"
           "]",
           (unsigned)poleId, (unsigned)poleId, (unsigned)poleId);
  sendMessageWithKeyboard(chatId, msg, kb);
}

void GwTelegramBot::showDetachConfirm(int64_t chatId, uint16_t poleId) {
  RegisteredPole *p = gwRegistry.findPoleById(poleId);
  if (!p) {
    showDeleteMenu(chatId, 0);
    return;
  }
  char pName[48], execCb[24], cancelCb[24], body[320];
  escapeMdText(tgPoleDisplayName(p), pName, sizeof(pName));
  snprintf(execCb, sizeof(execCb), "REM_CONFIRM:%u", (unsigned)poleId);
  snprintf(cancelCb, sizeof(cancelCb), "DEL_PROMPT:%u", (unsigned)poleId);
  snprintf(body, sizeof(body),
           "⚠️ *CONFIRM TEMPORARY DETACH*\n"
           "Pole *%s* (`0x%04X`) will be detached and sent `PKT_CMD_NODE_DETACH`.\n"
           "It will NOT be blacklisted.",
           pName, (unsigned)poleId);
  sendActionConfirmCard(chatId, execCb, body, "✅ YES, DETACH POLE", cancelCb);
}

void GwTelegramBot::showDeleteConfirm(int64_t chatId, uint16_t poleId) {
  RegisteredPole *p = gwRegistry.findPoleById(poleId);
  if (!p) {
    showDeleteMenu(chatId, 0);
    return;
  }
  char pName[48], macStr[18], execCb[24], cancelCb[24], body[360];
  escapeMdText(tgPoleDisplayName(p), pName, sizeof(pName));
  tgFormatMacColon(p->mac, macStr);
  snprintf(execCb, sizeof(execCb), "DEL_CONFIRM:%u", (unsigned)poleId);
  snprintf(cancelCb, sizeof(cancelCb), "DEL_PROMPT:%u", (unsigned)poleId);
  snprintf(body, sizeof(body),
           "🚨 *CONFIRM PERMANENT REVOCATION*\n"
           "Pole *%s* (`0x%04X`, MAC `%s`) will be permanently blacklisted and "
           "sent `PKT_CMD_NODE_REVOKE`.",
           pName, (unsigned)poleId, macStr);
  sendActionConfirmCard(chatId, execCb, body, "🚨 YES, REVOKE PERMANENTLY", cancelCb);
}

void GwTelegramBot::showConfirmAllPoles(int64_t chatId, uint8_t action) {
  uint8_t normAct = (action != 0) ? 1 : 0;
  uint8_t count = gwRegistry.getActiveCount();
  char buf[384];
  snprintf(buf, sizeof(buf),
           "⚠️ *GRID-WIDE CONTROL WARNING*\n"
           "Action: *%s ALL FEEDERS ACROSS ENTIRE MESH*\n"
           "Total Active Field Poles: *%u*\n"
           "Total Relays Affected: *Up to %u*\n\n"
           "Are you sure you want to broadcast this command across all "
           "registered field nodes?",
           (normAct == 1) ? "⚡ ENERGIZE (TURN ON)"
                          : "🚨 DE-ENERGIZE (TURN OFF)",
           count, count * 6);

  char execCb[24];
  snprintf(execCb, sizeof(execCb), "ALL:EXEC:%u", (unsigned)normAct);
  armActionConfirm(chatId, execCb);

  char kb[220];
  snprintf(kb, sizeof(kb),
           "["
           "[{\"text\":\"%s YES, EXECUTE ALL\",\"callback_data\":\"%s\"}],"
           "[{\"text\":\"❌ CANCEL\",\"callback_data\":\"MENU:MAIN\"}]"
           "]",
           (normAct == 1) ? "⚡" : "🚨", execCb);

  sendMessageWithKeyboard(chatId, buf, kb);
}

void GwTelegramBot::showFeederScheduleMenu(int64_t chatId, uint8_t page) {
  char timeStr[48];
  gwSchedule.getIstTimeStr(timeStr, sizeof(timeStr));
  bool synced = gwSchedule.isTimeSynced();

  uint8_t count = gwSchedule.getScheduleCount();

  char buf[896];
  snprintf(buf, sizeof(buf),
           "⏰ *FEEDER TIMER & SCHEDULE MANAGEMENT*\n"
           "🕒 *System Time:* `%s`\n"
           "📶 *Time Sync Status:* %s\n"
           "Active Rules: *%u / %d*\n"
           "",
           timeStr,
           synced ? "✅ SYNCHRONIZED (IST UTC+05:30)"
                  : "⚠️ TIME_UNSYNCED (Scheduled ON blocked)",
           count, GW_MAX_SCHEDULE_RULES);

  if (count == 0) {
    strncat(buf,
            "No active schedule rules. You can arm quick auto-OFF timers or "
            "configure daily schedules:",
            sizeof(buf) - strlen(buf) - 1);
  } else {
    for (uint8_t i = 0; i < count && i < 4; i++) {
      const FeederScheduleRule *r = gwSchedule.getSchedule(i);
      if (!r)
        continue;
      char ruleLine[128];
      if (r->autoOffArmed) {
        snprintf(ruleLine, sizeof(ruleLine),
                 "• Pole 0x%04X F%u: Auto-OFF in %lu min [%s]\n", r->poleId,
                 r->feederId, (unsigned long)r->autoOffMinutes,
                 r->enabled ? "ACTIVE" : "PAUSED");
      } else {
        snprintf(ruleLine, sizeof(ruleLine),
                 "• Pole 0x%04X F%u: ON %02d:%02d | OFF %02d:%02d [%s]\n",
                 r->poleId, r->feederId, r->onHour, r->onMinute, r->offHour,
                 r->offMinute, r->enabled ? "ENABLED" : "PAUSED");
      }
      strncat(buf, ruleLine, sizeof(buf) - strlen(buf) - 1);
    }
  }

  // Action buttons
  String kb = "[";
  kb += "[{\"text\":\"➕ Configure Schedule for a "
        "Pole\",\"callback_data\":\"SCHED:CHOOSE:0\"}],";
  if (count > 0) {
    kb += "[{\"text\":\"🗑️ Clear All Schedule "
          "Rules\",\"callback_data\":\"SCHED:CLEAR\"}],";
  }
  kb += "[{\"text\":\"🕒 Mesh Time "
        "Sync\",\"callback_data\":\"MENU:TIMESYNC\"},{\"text\":\"🔄 "
        "Refresh\",\"callback_data\":\"MENU:SCHED:0\"}],";
  kb += "[{\"text\":\"🔙 Main Menu\",\"callback_data\":\"MENU:MAIN\"}]]";

  sendMessageWithKeyboard(chatId, buf, kb.c_str());
}

void GwTelegramBot::showSchedulePoleSelect(int64_t chatId, uint8_t page) {
  uint8_t total = gwRegistry.getActiveCount();
  if (total == 0) {
    sendMessage(chatId, "⚠️ No active poles available to schedule.");
    showFeederScheduleMenu(chatId, 0);
    return;
  }
  uint8_t pageSize = 3;
  uint8_t totalPages = (total + pageSize - 1) / pageSize;
  if (page >= totalPages)
    page = totalPages - 1;
  uint8_t startIndex = page * pageSize;

  char buf[300];
  snprintf(buf, sizeof(buf),
           "⏰ *SELECT POLE TO SCHEDULE (Page %u of %u)*\n"
           "Choose a pole to configure timers or recurring daily schedules:",
           page + 1, totalPages);

  String kb = "[";
  appendPagedPoleRowsKb(kb, startIndex, pageSize, total, "SCHED:P", false);

  tgAppendKbNavRow(kb, "SCHED:CHOOSE", page, totalPages, nullptr, nullptr,
                   "🔙 Cancel", "MENU:SCHED:0");

  sendMessageWithKeyboard(chatId, buf, kb.c_str());
}

void GwTelegramBot::showScheduleFeederSelect(int64_t chatId, uint16_t poleId,
                                             uint8_t page) {
  RegisteredPole *p = gwRegistry.findPoleById(poleId);
  if (!p) {
    sendMessage(chatId, "❌ Pole not found in active registry.");
    showFeederScheduleMenu(chatId, 0);
    return;
  }
  char dName[64], loc[96];
  escapeMdText((strlen(p->displayName) > 0) ? p->displayName : p->stringId,
               dName, sizeof(dName));
  escapeMdText((strlen(p->location) > 0) ? p->location : "Unassigned Location",
               loc, sizeof(loc));

  if (page > 1)
    page = 1;

  char buf[512];
  snprintf(buf, sizeof(buf),
           "⏰ *SELECT FEEDER TARGET: %s [Page %u/2]*\n"
           "Pole ID: `POLE-%04d (0x%04X)`\n"
           "Location: *%s*\n\n"
           "Choose a feeder (or ALL Feeders) to set timer or schedule:",
           dName, (unsigned int)(page + 1), p->poleId, p->poleId, loc);
  truncateUtf8Safe(buf, sizeof(buf));

  String kb;
  kb.reserve(512);
  kb = "[";
  uint8_t startF = (page == 0) ? 1 : 4;
  uint8_t endF = (page == 0) ? 3 : 6;
  char fJson[32], btnTxt[56], cb[24];
  if (page == 0) {
    char allCb[24];
    snprintf(allCb, sizeof(allCb), "SCHED:F:%u:0", (unsigned)p->poleId);
    kb += "[";
    tgAppendKbBtn(kb, "⚡ ALL Feeders", allCb, true);
    escapeJsonText(getFeederName(p->poleId, 1), fJson, sizeof(fJson));
    snprintf(btnTxt, sizeof(btnTxt), "F1: %s", fJson);
    snprintf(cb, sizeof(cb), "SCHED:F:%u:1", (unsigned)p->poleId);
    tgAppendKbBtn(kb, btnTxt, cb, false);
    kb += "],[";
    for (uint8_t fid = 2; fid <= endF; fid++) {
      escapeJsonText(getFeederName(p->poleId, fid), fJson, sizeof(fJson));
      snprintf(btnTxt, sizeof(btnTxt), "F%u: %s", (unsigned)fid, fJson);
      snprintf(cb, sizeof(cb), "SCHED:F:%u:%u", (unsigned)p->poleId, (unsigned)fid);
      tgAppendKbBtn(kb, btnTxt, cb, fid < endF);
    }
    kb += "],[";
    char navCb[28];
    snprintf(navCb, sizeof(navCb), "SCHED:FDRS:%u:1", (unsigned)p->poleId);
    tgAppendKbBtn(kb, "Next ▶ (F4-F6)", navCb, true);
    tgAppendKbBtn(kb, "🔙 Back", "SCHED:CHOOSE:0", false);
    kb += "]]";
  } else {
    kb += "[";
    for (uint8_t fid = startF; fid <= 5; fid++) {
      escapeJsonText(getFeederName(p->poleId, fid), fJson, sizeof(fJson));
      snprintf(btnTxt, sizeof(btnTxt), "F%u: %s", (unsigned)fid, fJson);
      snprintf(cb, sizeof(cb), "SCHED:F:%u:%u", (unsigned)p->poleId, (unsigned)fid);
      tgAppendKbBtn(kb, btnTxt, cb, fid < 5);
    }
    kb += "],[";
    escapeJsonText(getFeederName(p->poleId, 6), fJson, sizeof(fJson));
    snprintf(btnTxt, sizeof(btnTxt), "F6: %s", fJson);
    snprintf(cb, sizeof(cb), "SCHED:F:%u:6", (unsigned)p->poleId);
    tgAppendKbBtn(kb, btnTxt, cb, true);
    char navCb[28];
    snprintf(navCb, sizeof(navCb), "SCHED:FDRS:%u:0", (unsigned)p->poleId);
    tgAppendKbBtn(kb, "◀ Prev (Back)", navCb, false);
    kb += "]]";
  }

  sendMessageWithKeyboard(chatId, buf, kb.c_str());
}

void GwTelegramBot::showScheduleActionSelect(int64_t chatId, uint16_t poleId,
                                             uint8_t feederId) {
  RegisteredPole *p = gwRegistry.findPoleById(poleId);
  if (!p) {
    sendMessage(chatId, "❌ Pole not found.");
    showFeederScheduleMenu(chatId, 0);
    return;
  }
  char dName[64], fName[48];
  escapeMdText((strlen(p->displayName) > 0) ? p->displayName : p->stringId,
               dName, sizeof(dName));
  escapeMdText((feederId == 0) ? "ALL Feeders"
                               : getFeederName(p->poleId, feederId),
               fName, sizeof(fName));

  char buf[450];
  snprintf(buf, sizeof(buf),
           "⏰ *CONFIGURE SCHEDULE: %s*\n"
           "Pole: *%s* (`0x%04X`)\n"
           "Target: *%s*\n\n"
           "Select an Auto-OFF timer duration or a recurring daily schedule:",
           dName, dName, p->poleId, fName);

  char kb[600];
  snprintf(kb, sizeof(kb),
           "["
           "[{\"text\":\"⏱️ 30m "
           "Auto-OFF\",\"callback_data\":\"SCHED:ARM:%u:%u:30\"},{\"text\":\"⏱️ "
           "1h Auto-OFF\",\"callback_data\":\"SCHED:ARM:%u:%u:60\"}],"
           "[{\"text\":\"⏱️ 2h "
           "Auto-OFF\",\"callback_data\":\"SCHED:ARM:%u:%u:120\"},{\"text\":"
           "\"🌅 Daily (18:30 - "
           "06:00)\",\"callback_data\":\"SCHED:DAILY:%u:%u:18:30:6:0\"}],"
           "[{\"text\":\"🌃 Daily (20:00 - "
           "05:00)\",\"callback_data\":\"SCHED:DAILY:%u:%u:20:0:5:0\"},{"
           "\"text\":\"🔙 Back\",\"callback_data\":\"SCHED:P:%u\"}]"
           "]",
           p->poleId, feederId, p->poleId, feederId, p->poleId, feederId,
           p->poleId, feederId, p->poleId, feederId, p->poleId);

  sendMessageWithKeyboard(chatId, buf, kb);
}

void GwTelegramBot::showMeshTimeSync(int64_t chatId) {
  char timeStr[48];
  gwSchedule.getIstTimeStr(timeStr, sizeof(timeStr));
  GwTimeSyncSummary ts;
  gwSchedule.getTimeSyncSummary(ts);

  char buf[760];
  snprintf(buf, sizeof(buf),
           "🕒 *MESH TIME SYNCHRONIZATION*\n"
           "• Gateway Clock: `%s`\n"
           "• NTP Status: %s\n"
           "• Last Sync Seq: `#%lu` (Epoch `%lu`)\n"
           "• Active Poles: *%u* | Confirmed: *%u* | Sent: *%u* | Unsynced: *%u* | Failed: *%u*\n",
           timeStr,
           ts.gatewayTimeSynced ? "✅ TIME_SYNCED" : "⚠️ TIME_UNSYNCED (NTP pending)",
           (unsigned long)ts.lastBroadcastSeq, (unsigned long)ts.lastBroadcastEpoch,
           (unsigned)ts.totalActivePoles, (unsigned)ts.confirmedCount,
           (unsigned)ts.sentCount, (unsigned)ts.unsyncedCount,
           (unsigned)ts.failedCount);

  uint8_t listed = 0;
  uint8_t totalP = gwRegistry.getActiveCount();
  for (uint8_t i = 0; i < totalP && listed < 6; i++) {
    const RegisteredPole *p = gwRegistry.getPoleByIndex(i);
    if (!p || p->status != POLE_STATUS_ACTIVE) continue;
    TimeSyncNodeState st = gwSchedule.getPoleTimeSyncState(p->poleId);
    char line[64];
    snprintf(line, sizeof(line), "• `0x%04X`: %s\n", (unsigned)p->poleId,
             timeSyncNodeStateToString(st));
    strncat(buf, line, sizeof(buf) - strlen(buf) - 1);
    listed++;
  }
  truncateUtf8Safe(buf, sizeof(buf));

  const char *kb = "["
                   "[{\"text\":\"📡 Broadcast Mesh Time "
                   "Sync\",\"callback_data\":\"TIMESYNC:EXEC\"}],"
                   "[{\"text\":\"🔄 Refresh "
                   "Status\",\"callback_data\":\"MENU:TIMESYNC\"},{\"text\":"
                   "\"🔙 Main Menu\",\"callback_data\":\"MENU:MAIN\"}]"
                   "]";

  sendMessageWithKeyboard(chatId, buf, kb);
}

void GwTelegramBot::showWifiSettings(int64_t chatId) {
  char buf[384];
  snprintf(buf, sizeof(buf),
           "📶 *WI-FI CONFIGURATION & STATUS*\n"
           "• SSID: `%s` (%d dBm)\n"
           "• IP: `%s` | Rollback: `18s`\n"
           "Reply: `/wifi <NewSSID> <NewPassword>`",
           gwWifi.getActiveSsid(), gwWifi.getRssi(), gwWifi.getLocalIp());
  truncateUtf8Safe(buf, sizeof(buf));

  const char *kb =
      "["
      "[{\"text\":\"🔄 Refresh "
      "Wi-Fi\",\"callback_data\":\"MENU:WIFI\"},{\"text\":\"✏️ Change "
      "Wi-Fi\",\"callback_data\":\"WIFI:CHANGE\"}],"
      "[{\"text\":\"🔙 Main Menu\",\"callback_data\":\"MENU:MAIN\"}]"
      "]";
  sendMessageWithKeyboard(chatId, buf, kb);
}

void GwTelegramBot::showFirmwareOta(int64_t chatId) {
  char buf[384];
  snprintf(buf, sizeof(buf),
           "📲 *FIRMWARE & SECURE OTA*\n"
           "• FW: `v%d.%d.%d (%s)` | Target: `ESP32-S3`\n"
           "• Crypto: `ECDSA P-256 + SHA-256` | Anti-Rollback: `v10`\n"
           "• OTA Status: `%s`",
           MSCB_FW_VERSION_MAJOR, MSCB_FW_VERSION_MINOR, MSCB_FW_VERSION_PATCH,
           MSCB_SYSTEM_CODENAME, gwOtaStateToString(gwFwMgr.getState()));
  truncateUtf8Safe(buf, sizeof(buf));

  const char *kb =
      "["
      "[{\"text\":\"🔍 Check "
      "Status\",\"callback_data\":\"OTA:CHECK\"},{\"text\":\"🔄 Run "
      "Self-Test\",\"callback_data\":\"OTA:TEST\"}],"
      "[{\"text\":\"🔙 Main Menu\",\"callback_data\":\"MENU:MAIN\"}]"
      "]";
  sendMessageWithKeyboard(chatId, buf, kb);
}

void GwTelegramBot::showAlarmLog(int64_t chatId) {
  char buf[1024];
  size_t off = gwAuditLog.formatReportMarkdown(buf, sizeof(buf), 8);
  snprintf(buf + off, sizeof(buf) - off,
           "\nPending HB Alerts: %u | Queued Tg Alerts: %u",
           (unsigned)gwHeartbeat.getAlertQueueCount(),
           (unsigned)notifyQueueCount);
  truncateUtf8Safe(buf, sizeof(buf));

  const char *kb = "["
                   "[{\"text\":\"🔄 Refresh "
                   "Log\",\"callback_data\":\"MENU:ALARMS\"},{\"text\":\"🔙 "
                   "Main Menu\",\"callback_data\":\"MENU:MAIN\"}]"
                   "]";
  sendMessageWithKeyboard(chatId, buf, kb);
}

void GwTelegramBot::showSettingsMenu(int64_t chatId) {
  char buf[384];
  snprintf(buf, sizeof(buf),
           "⚙️ *SYSTEM CONFIGURATION*\n"
           "• Heartbeat Interval: *%u seconds*\n"
           "• Node Offline Timeout: *%u seconds*\n"
           "• LoRa Sync Word: `0x12` | Freq: `433.920 MHz`\n"
           "Quick tools & heartbeat rate:",
           gwHeartbeat.getHeartbeatIntervalSec(),
           gwHeartbeat.getOfflineTimeoutSec());

  const char *kb =
      "["
      "[{\"text\":\"⏱️ HB: 10s\",\"callback_data\":\"CFG:HB:10\"},{\"text\":\"⏱️ "
      "HB: 30s\",\"callback_data\":\"CFG:HB:30\"},{\"text\":\"⏱️ HB: "
      "60s\",\"callback_data\":\"CFG:HB:60\"}],"
      "[{\"text\":\"🚫 Revocation List\",\"callback_data\":\"MENU:REVOKED\"},"
      "{\"text\":\"🗑️ Remove Pole\",\"callback_data\":\"MENU:DEL:0\"}],"
      "[{\"text\":\"🔙 Main Menu\",\"callback_data\":\"MENU:MAIN\"}]"
      "]";
  sendMessageWithKeyboard(chatId, buf, kb);
}

