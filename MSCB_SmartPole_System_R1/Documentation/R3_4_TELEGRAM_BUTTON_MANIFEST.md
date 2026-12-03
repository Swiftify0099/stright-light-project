# MSCB Smart Pole R3.4 — Complete Telegram Button Manifest & Pipeline Verification

Every Inline Keyboard callback pattern and Persistent Reply Keyboard button generated in `GwTelegramBot.cpp` and `GwTgScreens.cpp` is mapped 1:1 to a deterministic handler in `handleCallback()` (`GwTelegramBot.cpp L5123..5911`) or `handleCommand()`. Unknown payloads increment diagnostics (`unknownCallbackCount`) and return an explicit notice (`Stale/invalid callback` or `Unknown command`) rather than silently succeeding or falling back to Main Menu.

---

## 1. Inline & Reply Keyboard Processing Pipelines

1. **Inline Pipeline**: `getUpdates` JSON -> `peekTelegramTopLevelMeta` & `parseTelegramMessageObj` -> RX Queue (`enqueueRxEvent`) -> Immediate `answerCallbackQueryImmediate` -> `isAuthorizedSender` check -> Duplicate tap check (`isDuplicateActionCallback`, 19 action patterns in `kActionPats`) -> `handleCallback` (`kExactCbScreens` -> `kPagedCb` -> prefix branch -> `reportInvalidCallbackParams` / `unknownCallbackCount`).
2. **Reply Pipeline**: `message.text` -> `tgHasNormalizedControlText` / `tgCmdEqualsNormalized` (strips `U+FE0F` emoji variation selectors) -> `handleCommand`: numeric `1..14` (`openQuickScreen`) -> slash table (`kSlashScreens` & parameterized slash commands) -> `kReplyBtns` (18 buttons) -> wizard text input -> `Unknown command` short help.

---

## 2. Main Menu Layout (Strict 6 Buttons)

Implemented in `GwTgScreens.cpp::showMainMenu` (`L80-103`):

| Row | Button Label | `callback_data` | Handler | Auth & Confirm |
| :---: | :--- | :--- | :--- | :--- |
| 1 | `📊 1. Dashboard` | `MENU:DASH` | `kExactCbScreens` -> `showDashboard` | Admin / No confirm |
| 1 | `💡 2. Pole Directory (<N>)` | `MENU:POLES:0` | `kPagedCb` -> `showPolesMenu(0)` | Admin / No confirm |
| 2 | `🌲 3. Sub-Gateways (<N>)` | `MENU:SUBGW:0` | `kPagedCb` -> `showSubGatewaysMenu(0)` | Admin / No confirm |
| 2 | `🔌 4. Feeder Control` | `MENU:FDR:0` | `MENU:FDR:` -> `showFeederPoleSelectMenu(0)` | Admin / No confirm |
| 3 | `📋 5. Registrations (<N>)` | `MENU:REG:0` | `kPagedCb` -> `showRegistrationsMenu(0)` | Admin / No confirm |
| 3 | `⚙️ 6. Settings` | `MENU:CONFIG` | `kExactCbScreens` -> `showSettingsMenu` | Admin / No confirm |

---

## 3. Complete Inline Callback Manifest

| Callback Prefix / Exact | Generator Functions | Handler Branch (`GwTelegramBot.cpp`) | Confirmation Required | Expected Side Effect / Result | Automated Verification |
| :--- | :--- | :--- | :--- | :--- | :--- |
| `MENU:MAIN` | Footers across all menus | `kExactCbScreens` -> `openQuickScreen(23)` | Clears armed grid/emerg confirms | Opens 6-button Main Menu | `test_r3_4_button_manifest_acceptance`, `test_r3_3_3` |
| `MENU:DASH` | `showMainMenu`, `showDashboard` | `kExactCbScreens` -> `showDashboard` | No | Renders Gateway RF/Wi-Fi/Security/Pole dashboard | `test_r3_4_button_manifest_acceptance` |
| `MENU:TOPO` / `MENU:TOPO:<pg>` | `showDashboard`, `showSubGatewaysMenu`, `showTopologyMenu` | `kExactCbScreens` / `kPagedCb` -> `showTopologyMenu` | No | Renders cycle-safe DFS hierarchy tree | `test_r3_4_button_manifest_acceptance`, `test_r4` |
| `MENU:SUBGW` / `MENU:SUBGW:<pg>` | `showMainMenu`, `showDashboard`, `showTopologyMenu`, `showSubGatewayDetail` | `kExactCbScreens` / `kPagedCb` -> `showSubGatewaysMenu` | No | Lists poles acting as active Sub-GW routers (`countSubGwChildren > 0`) | `test_r3_4_button_manifest_acceptance`, `test_r4` |
| `SUBGW_SEL:<pid>` | `showSubGatewaysMenu`, `showTopologyMenu`, confirm cancel | `L5203` `cancelActionConfirms("SUBGW_EXEC:<pid>:")` -> `showSubGatewayDetail` | No | Shows Sub-GW 1. Mesh Role + 2. Local Physical Relays + Subtree stats | `test_r3_4_button_manifest_acceptance` |
| `SUBGW_CONF:<pid>:<0\|1>` | `showSubGatewayDetail` | `L5210` `sendActionConfirmCard("SUBGW_EXEC:<pid>:<act>")` | Arms 2-step confirm | Displays local-only confirm card (leaf guard checked) | `test_r3_4_button_manifest_acceptance` |
| `SUBGW_EXEC:<pid>:<0\|1>` | Confirm card from `SUBGW_CONF` | `L5247` `consumeActionConfirm` -> `cmdSubGwLocal` | **Yes (120s TTL)** | Enqueues `CMD_TARGET_SUBGW_LOCAL` via `gwCmdEngine`; refuses unconfirmed | `test_r3_4_button_manifest_acceptance` |
| `SUBGW_CH:<pid>:<pg>` | `showSubGatewaysMenu` / children list | `L5272` `showSubGatewayChildren` | No | Lists direct routed children of Sub-GW | `test_r3_4_button_manifest_acceptance` |
| `SUBTREE_CONF:<pid>:<0\|1>` | `showSubGatewayDetail` | `L5279` `GwCommandTargetResolver::resolve(SUBGW_SUBTREE)` -> confirm card | Arms 2-step confirm | Shows resolved recursive BFS target count & cycle/pending skips | `test_r3_4_button_manifest_acceptance` |
| `SUBTREE_EXEC:<pid>:<0\|1>` | Confirm card from `SUBTREE_CONF` | `L5316` `consumeActionConfirm` -> `cmdSubtree` | **Yes (120s TTL)** | Executes `CMD_TARGET_SUBGW_SUBTREE` batch across root + descendants | `test_r3_4_command_engine_subtree_e2e` |
| `MENU:POLES` / `MENU:POLES:<pg>` | `showMainMenu`, `showPoleDetail`, `cmdReassignParent`, `cmdTempRemoveConfirm` | `kExactCbScreens` / `kPagedCb` -> `showPolesMenu` | No | Paginated (3 poles/page, <=6 btns) registered Pole Directory | `test_r3_4_button_manifest_acceptance` |
| `P_SEL:<pid>` | `showPolesMenu`, `cmdPingPole`, `showPoleDetail` backlinks | `L5384` `cancelActionConfirms(P_ALL_*)` -> `showPoleDetail` | No | Displays pole RF, parent, health, bus voltage, F1..F6 status | `test_r3_4_button_manifest_acceptance` |
| `POLE_MANAGE:<pid>` | `showPoleDetail` | `L5337` `showPoleManageMenu` | No | Ping / Change Parent / Detach or Revoke sub-menu | `test_r3_4_button_manifest_acceptance` |
| `PING_POLE:<pid>` | `showPoleManageMenu`, `buildDownPoleControlKeyboard` | `L5663` `cmdPingPole(pid, true)` | No | Sends diagnostic `PKT_DIAG_PING` (`PONG RECEIVED` async notice) | `test_r3_2_2_registration_telegram` |
| `P_EDIT:<pid>` | Pole detail helper | `L5893` | No | Sends `/name <pid>` and `/fname <pid>` command instructions | `test_r3_4_button_manifest_acceptance` |
| `P_FDRS:<pid>` / `P_FDRS:<pid>:<pg>` | `showPoleDetail`, `showSubGatewayDetail`, `service` (PONG) | `L5441` `showPoleFeederList` | No | Opens 2-page 6-button feeder selector (`F1..F4` pg0, `F5..F6` pg1) | `test_r3_4_button_manifest_acceptance` |
| `FDR_VIEW:<pid>:<fid>` | `showPoleFeederList`, `showFeederControlDetail` | `L5449` `cancelActionConfirms(F_ON)` -> `showFeederControlDetail` | No | Shows commanded state, AUX contact state, MCB switch state | `test_r3_4_button_manifest_acceptance` |
| `F_CONF_ON:<pid>:<fid>` | `showFeederControlDetail` | `L5460` `sendActionConfirmCard("F_ON:<pid>:<fid>")` | Arms 2-step confirm | Displays feeder ON safety confirmation card | `test_r3_2_2_registration_telegram` |
| `F_ON:<pid>:<fid>` | `F_CONF_ON` confirm card | `L5482` `consumeActionConfirm` -> `cmdFeeder(1)` | **Yes (120s TTL)** | Enqueues single-feeder ON via `gwCmdEngine` | `test_r3_2_2_registration_telegram` |
| `F_OFF:<pid>:<fid>` | `showFeederControlDetail` | `L5496` `cmdFeeder(0)` | No (safe de-energize) | Enqueues single-feeder OFF immediately via `gwCmdEngine` | `test_r3_real_hardware_functional_repair` |
| `F_SEL:<pid>` / `F_PAGE:<pg>` | `showFeederPoleSelectMenu` | `L5405` / `kPagedCb` | No | Selects pole or page inside Feeder Dashboard | `test_r3_4_button_manifest_acceptance` |
| `F_SET:<pid>:<fid>:<act>` / `F_TOG:<pid>:<fid>` / `F_ALL:<pid>:<act>` | Programmatic / direct dashboard buttons | `L5408`, `L5424`, `L5416` | Debounced (`GW_TG_CB_DEBOUNCE_MS`) | Dispatches `cmdFeeder` or `cmdAll` via `gwCmdEngine` | `test_r3_4_wire_e2e_pipeline`, `test_r4` |
| `P_ALL_ON_CONFIRM:<pid>` / `P_ALL_OFF_CONFIRM:<pid>` | `showPoleDetail`, `buildDownPoleControlKeyboard` | `L5505` `sendActionConfirmCard` | Arms 2-step confirm | Confirms all 6 feeders ON or OFF on target pole | `test_r3_4_button_manifest_acceptance` |
| `P_ALL_ON:<pid>` / `P_ALL_OFF:<pid>` | Confirm cards above | `L5524`, `L5533` `consumeActionConfirm` -> `cmdAll` | **Yes (120s TTL)** | Executes `CMD_TARGET_POLE_ALL_FEEDERS` via `gwCmdEngine` | `test_r3_2_2_registration_telegram` |
| `MENU:ALLCTRL` | `showFeederPoleSelectMenu`, `showEmergencyOffConfirm` | `kExactCbScreens` -> `showGridAllControlMenu` | No | Grid-Wide Network ALL ON/OFF & Emergency OFF hub | `test_r3_4_button_manifest_acceptance` |
| `ALL:CONFIRM:<0\|1>` | `showGridAllControlMenu`, `buildDownPoleControlKeyboard` | `L5542` `showConfirmAllPoles` | Arms 2-step confirm | Displays active node count & relay warning before broadcast | `test_r3_4_button_manifest_acceptance` |
| `ALL:EXEC:<0\|1>` | `showConfirmAllPoles` | `L5545` `consumeActionConfirm` -> `executeAllPolesNetworkWide(act,0)` | **Yes (120s TTL)** | Executes `CMD_TARGET_ALL_ACTIVE_POLES` | `test_r3_4_button_manifest_acceptance` |
| `EMERG:CONF` / `EMERG:EXEC` | `showGridAllControlMenu` | `kExactCbScreens` (`EMERG:CONF`), `L5329` (`EMERG:EXEC`) | **Yes (120s TTL)** | Preempts any ON batch (`cancelBatch`), runs high-priority OFF across all active poles | `test_r3_4_button_manifest_acceptance`, `test_r3_4_command_engine_subtree_e2e` |
| `MENU:FGRP` / `MENU:FGRP:<pg>` | `showFeederPoleSelectMenu`, `showFeederGroupsMenu` | `kExactCbScreens` / `kPagedCb` | No | Lists logical circuits F1..F4 (pg0) & F5..F6 (pg1) across network | `test_r3_4_button_manifest_acceptance` |
| `FDR_GRP_VIEW:<fid>` | `showFeederGroupsMenu` | `L5339` `cancelActionConfirms(FDR_GRP_EXEC)` -> `showFeederGroupDetail` | No | Shows per-pole state of channel `F<fid>` | `test_r3_4_button_manifest_acceptance` |
| `FDR_GRP_CONF:<fid>:<0\|1>` / `FDR_GRP_EXEC:<fid>:<0\|1>` | `showFeederGroupDetail` | `L5345`, `L5369` -> `executeAllPolesNetworkWide(act, fid)` | **Yes (120s TTL)** | Dispatches `CMD_TARGET_LOGICAL_FEEDER_NETWORK` across active poles | `test_r3_4_button_manifest_acceptance` |
| `MENU:VOLT` / `MENU:VOLT:<pid>` / `VOLT_PREV:<pid>` / `VOLT_NEXT:<pid>` | `showDashboard`, `showPoleDetail`, `showVoltageDashboard` | `kExactCbScreens` / `L5392..5396` -> `showVoltageDashboard` | No | Displays fail-closed 3-phase VAC, Hz & 6 feeder CT statuses (never synthetic) | `test_r3_4_button_manifest_acceptance`, `test_r3_real` |
| `MENU:REG` / `MENU:REG:<pg>` | `showMainMenu`, alerts, `showPolesMenu` | `kExactCbScreens` / `kPagedCb` -> `showRegistrationsMenu` | No | Lists `PENDING_APPROVAL` join requests (1 pole/page, <=6 btns) | `test_r3_4_button_manifest_acceptance` |
| `REG:DET:<MAC12>` | `showRegistrationsMenu` | `L5665` `showPendingDetails` | No | Displays pending MAC, session/nonce, RSSI/SNR, draft metadata | `test_r3_4_button_manifest_acceptance` |
| `REG:WIZ:<MAC12>` / `REG:PARMENU:<MAC12>` / `REG:SKIP[:MAC12]` / `REG:CANCEL` | `showRegistrationsMenu`, `showWizardPrompt` | `L5554..5567`, `L5639..5655` | No | Runs 4-step interactive registration wizard | `test_r3_4_button_manifest_acceptance`, `test_r3_2_2` |
| `REG:PAR:<MAC12>:<pid>` | `showWizardPrompt` step 3 | `L5568` `setPendingWizardParent` | No | Selects uplink parent (GW or active Sub-GW) during wizard | `test_r3_2_2_registration_telegram` |
| `REG:CONFIRM:<MAC12>` / `REG:APP:<MAC12>` / `REG:RETRY:<MAC12>` / `REG:REJ:<MAC12>` | `showRegistrationsMenu`, `showWizardPrompt`, `showApprovedPoleCard` | `L5632, L5656, L5606, L5699` | Admin only | Dispatches `PKT_REGISTER_RESPONSE` (accept/retry/reject); active confirmed ONLY on first signed heartbeat | `test_r3_3_1_lifecycle`, `test_r3_2_2` |
| `MENU:PAR` / `MENU:PAR:<pg>` / `PAR_SEL:<pid>:<pg>` / `PAR_SET:<pid>:<par>` | `showTopologyMenu`, `showPoleManageMenu`, `showParentReassign*` | `kExactCbScreens` / `kPagedCb` / `L5730..5736` | Debounced (`PAR_SET`) | Cycle-free & max-hop-checked uplink parent reassignment (`cmdReassignParent`) | `test_r3_4_button_manifest_acceptance`, `test_r4` |
| `MENU:DEL` / `MENU:DEL:<pg>` / `DEL_PROMPT:<pid>` / `REM_PROMPT:<pid>` / `REM_CONFIRM:<pid>` / `REV_PROMPT:<pid>` / `DEL_CONFIRM:<pid>` | `showSettingsMenu`, `showPoleManageMenu`, `showDelete*` | `kExactCbScreens` / `kPagedCb` / `L5745..5764` | **Yes (120s TTL on `REM_CONFIRM` & `DEL_CONFIRM`)** | Two-step Temporary Detach (no blacklist) or Permanent Revoke (MAC blacklist) | `test_r3_4_button_manifest_acceptance`, `test_r3_3_1_lifecycle` |
| `MENU:REVOKED` / `RST:SEL:<MAC12>` / `RST:CONF:<MAC12>:<0\|1>` | `showSettingsMenu`, `showDeleteMenu`, `cmdRevoked` | `kExactCbScreens` / `L5672..5679` | Admin challenge | Lists revoked MACs and initiates `PKT_CMD_RESTORE_CHALLENGE` re-enrollment | `test_r3_3_1_lifecycle` |
| `MENU:SCHED` / `MENU:SCHED:<pg>` / `SCHED:CHOOSE:<pg>` / `SCHED:P:<pid>` / `SCHED:FDRS:<pid>:<pg>` / `SCHED:F:<pid>:<fid>` | `showGridAllControlMenu`, `showFeederSchedule*` | `kExactCbScreens` / `kPagedCb` / `L5772..5783` | No | Navigates schedule rules, pole picker, 2-page 6-btn feeder selector | `test_r3_4_button_manifest_acceptance`, `test_r3_real` |
| `SCHED:ARM:<pid>:<fid>:<min>` / `SCHED:DAILY:<...>` / `SCHED:CLEAR` | `showScheduleActionSelect`, `showFeederScheduleMenu` | `L5790, L5809, L5836` | Debounced | Arms monotonic Auto-OFF timer or NTP-gated IST daily schedule | `test_r3_4_timesync_schedule_failure_recovery` |
| `MENU:TIMESYNC` / `TIMESYNC:EXEC` | `showFeederScheduleMenu`, `showMeshTimeSync` | `kExactCbScreens` / `L5840` | Debounced | Renders per-pole `TIME_SYNC` ACK states & broadcasts signed `PKT_CMD_TIME_SYNC` | `test_r3_4_timesync_schedule_failure_recovery` |
| `MENU:WIFI` / `WIFI:CHANGE` / `MENU:OTA` / `OTA:CHECK` / `OTA:TEST` / `MENU:ALARMS` / `MENU:CONFIG` / `CFG:HB:<sec>` | `showWifiSettings`, `showFirmwareOta`, `showAlarmLog`, `showSettingsMenu` | `kExactCbScreens` / `L5865..5892` | No | Wi-Fi rollback info, ECDSA OTA diagnostics, `GwAuditLog` viewer, heartbeat rate toggle | `test_r3_4_button_manifest_acceptance` |

---

## 4. Persistent Reply Keyboard & Numeric Shortcuts

Handled uniformly in `GwTelegramBot::handleCommand` via `kReplyBtns[18]` (variation-selector normalized), numeric `1..14` -> `openQuickScreen(1..14)`, and `kSlashScreens` + parameterized slash commands (`/start`, `/menu`, `/help`, `/status`, `/poles`, `/subgateways`, `/subgw`, `/topology`, `/topo`, `/feeders`, `/feedergroups`, `/fgrp`, `/pole_on <id>`, `/pole_off <id>`, `/subgw_on <id>`, `/subgw_off <id>`, `/subtree_on <id>`, `/subtree_off <id>`, `/subgw_children <id>`, `/feeder <pid> <fid> <on|off>`, `/all <pid> <on|off>`, `/emerg_off`, `/reassign <pid> <par|gw>`, `/pole <id>`, `/ping <id>`, `/name`, `/fname`, `/reg_*`, `/approve_<MAC>`, `/reject_<MAC>`, `/delete_<pid>`, `/confirm_delete_<pid>`, `/revoked`, `/restore_<MAC>`, `/confirm_restore_<MAC>`, `/wifi`, `/config`).
