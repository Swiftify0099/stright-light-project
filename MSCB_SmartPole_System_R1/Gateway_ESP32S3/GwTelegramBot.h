/**
 * @file GwTelegramBot.h
 * @brief MSCB Smart Pole Gateway - Telegram Admin Interface
 * @version 1.0.0
 * 
 * Enforces:
 * - Admin authentication using strict explicit allowlist.
 * - Non-blocking HTTPS polling.
 * - Two-step deletion confirmation with revocation.
 * - Feeder command validation & ACK progression (no false-early success return).
 * - Safe Wi-Fi credential updates without echoing secrets.
 */

#ifndef GW_TELEGRAM_BOT_H
#define GW_TELEGRAM_BOT_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#if defined(ARDUINO)
  #include <Arduino.h>
  #include <WiFiClientSecure.h>
  #include <freertos/FreeRTOS.h>
  #include <freertos/task.h>
  #include <freertos/queue.h>
#else
  #include "../Tests/ArduinoMock.h"
#endif

#include "GwConfig.h"
#include "GwNodeRegistry.h"
#include "GwMeshCoordinator.h"
#include "GwHeartbeatMonitor.h"
#include "GwWiFiManager.h"
#include "GwFirmwareManager.h"
#include "GwScheduleManager.h"
#include "GwTelegramCert.h"
#include "GwCommandEngine.h"
#include "GwAuditLog.h"
#include "GwTgParser.h"
#include "GwTgMenuBuilder.h"

#define GW_TG_NOTIFY_QUEUE_CAPACITY 64
#define GW_TG_MAX_RETRIES           5
#define GW_TG_DEFAULT_THROTTLE_MS   3000UL
#define GW_TG_GROUP_BATCH_MAX       12
#define GW_TG_MAX_ADMIN_RECIPIENTS  12
// An ambiguous HTTP outcome is never resent immediately. After this quiet
// period only the still-unresolved admins are retried.
#define GW_TG_AMBIGUOUS_RECONCILE_MS 30000UL
// Network-wide ON/OFF is dispatched asynchronously: one tracked LoRa command
// per interval, so a 50-pole command cannot block the control loop or overflow
// the 16-entry ACK tracker.
#define GW_TG_NET_BATCH_INTERVAL_MS  1500UL
#define GW_TG_NET_BATCH_ALL_SETTLE_MS 6500UL
#define GW_TG_NET_BATCH_MAX_POLES    50
#define GW_TG_SINGLE_SEND_PACE_MS    120UL
#define GW_TG_SINGLE_MAX_RETRIES      3
#define GW_TG_TX_QUEUE_CAP            48
#define GW_TG_RX_QUEUE_CAP            48
#define GW_TG_RX_STAGING_CAP          16
#define GW_TG_TX_STAGING_CAP          16
#define GW_TG_TX_RESULT_CAP           16
#define GW_TG_UPDATE_DEDUP_CAP        32
#define GW_TG_RX_ENQUEUE_RETRIES      3
#define GW_TG_TX_ENQUEUE_RETRIES      3
#define GW_TG_CALLBACK_DATA_MAX_BYTES 64
#define GW_TG_CONFLICT_BACKOFF_MS     5000UL
#define GW_TG_POLL_STALL_BACKOFF_MS   25UL
#define GW_TG_CB_DEDUP_SIZE           12
#define GW_TG_CB_DEBOUNCE_MS          2000UL
#define GW_TG_CONFIRM_EXPIRY_MS       120000UL
#define GW_TG_CONFIRM_SLOTS           8

struct TgRecentCallback {
  bool     used;
  int64_t  chatId;
  char     data[64];
  uint32_t tsMs;
};

struct TgPendingActionConfirm {
  bool     active;
  bool     consumed;
  int64_t  chatId;
  char     execCb[40];
  uint32_t issuedMs;
};

enum TgNotifyEventType : uint8_t {
  TG_EVT_NONE             = 0,
  TG_EVT_SYSTEM_ONLINE    = 1,
  TG_EVT_PENDING_REG      = 2,
  TG_EVT_REG_CONFIRMED    = 3,
  TG_EVT_REG_REJECTED     = 4,
  TG_EVT_REVOKED_REAPPEAR = 5,
  TG_EVT_POLE_OFFLINE     = 6,
  TG_EVT_POLE_UNREACHABLE = 7,
  TG_EVT_POLE_RECOVERED   = 8,
  TG_EVT_CMD_RESULT       = 9,
  TG_EVT_GENERAL_ALERT    = 10
};

enum TgDeliveryState : uint8_t {
  TG_DELIVERY_PENDING           = 0,
  TG_DELIVERY_RETRY_SCHEDULED   = 1,
  TG_DELIVERY_SENT_CONFIRMED    = 2,
  TG_DELIVERY_UNKNOWN_AMBIGUOUS = 3,
  TG_DELIVERY_FAILED_PERMANENT  = 4
};

enum TgTlsStatus : uint8_t {
  TG_TLS_OK                      = 0,
  TG_TLS_ERR_TIME_UNSYNCED       = 1,
  TG_TLS_ERR_CERT_UNAVAILABLE    = 2,
  TG_TLS_ERR_CERT_INVALID        = 3,
  TG_TLS_ERR_HANDSHAKE_FAILED    = 4,
  TG_TLS_ERR_NETWORK_UNAVAILABLE = 5
};

enum TgTransportOutcome : uint8_t {
  TG_TX_OK                = 0,
  TG_TX_PARSE_ERROR       = 1,
  TG_TX_RATE_LIMITED      = 2,
  TG_TX_TRANSIENT_FAILURE = 3,
  TG_TX_AMBIGUOUS_TIMEOUT = 4,
  TG_TX_PERMANENT_ERROR   = 5,
  TG_TX_CONFLICT          = 6
};

struct TgDiagCounters {
  uint32_t updatesReceivedCount;
  uint32_t inlineCallbacksReceivedCount;
  uint32_t replyMessagesReceivedCount;
  uint32_t updatesAcceptedCount;
  uint32_t updatesStagedCount;
  uint32_t updatesProcessedCount;
  uint32_t duplicateUpdateCount;
  uint32_t callbackAnswerOkCount;
  uint32_t callbackAnswerFailCount;
  uint32_t rxQueueOverflowCount;
  uint32_t rxStagingOverflowCount;
  uint32_t txQueueOverflowCount;
  uint32_t txQueueDropCount;
  uint32_t txStagingRetryOkCount;
  uint32_t successfulKeyboardSends;
  uint32_t failedKeyboardSends;
  uint32_t invalidMarkupCount;
  uint32_t unknownCallbackCount;
  uint32_t unauthorizedCallbackCount;
  uint32_t apiErrorCount;
  uint32_t badRequest400Count;
  uint32_t unauthorized401Count;
  uint32_t forbidden403Count;
  uint32_t conflict409Count;
  uint32_t rateLimit429Count;
  uint32_t server5xxCount;
  uint32_t activePollingWorkers;
};

struct TgWorkerIncomingEvent {
  bool     isCallback;
  bool     callbackAnswered;
  bool     isGroupChat;
  int64_t  chatId;
  int64_t  fromUserId;
  int64_t  updateId;
  char     callbackQueryId[64];
  char     text[256];
};

struct TgPendingUpdateSlot {
  bool                  occupied;
  uint8_t               enqueueAttempts;
  uint32_t              stagedAtMs;
  TgWorkerIncomingEvent ev;
};

struct TgWorkerJob;

struct TgTxStagingSlot {
  bool         occupied;
  uint8_t      attempts;
  uint32_t     lastAttemptMs;
  TgWorkerJob* job;
};

typedef bool (*TgMockApiFn)(const char* method, const char* jsonBody,
                            int& outHttpStatus, String& outRespBody,
                            uint32_t& outRetryAfterSec);

struct TgNotifyQueueItem {
  bool              active;
  uint32_t          eventId;
  TgNotifyEventType eventType;
  uint8_t           mac[6];
  uint16_t          poleId;
  uint32_t          eventTimestampSec;
  char              reason[48];
  char              dedupKey[48];
  char              text[384];
  TgDeliveryState   deliveryState;
  uint8_t           retryCount;
  uint32_t          nextAttemptMs;
  uint32_t          lastAttemptMs;
  // Per-recipient delivery truth. Bit N corresponds to the Nth unique admin in
  // the gateway allowlist. An event is terminal only when every admin is either
  // confirmed or permanently failed - one successful send is NOT "delivered".
  uint16_t          adminsConfirmedMask;
  uint16_t          adminsPermanentFailMask;
};

struct TgBroadcastSummary {
  uint8_t            totalRecipients;
  uint8_t            confirmedCount;
  uint8_t            ambiguousCount;
  uint8_t            transientFailCount;
  uint8_t            permanentFailCount;
  uint32_t           maxRetryAfterSec;
  TgTransportOutcome overallOutcome;
  uint16_t           recipientMask;      // all admins addressed in this pass
  uint16_t           confirmedMask;      // admins with a confirmed send
  uint16_t           permanentFailMask;  // admins Telegram permanently rejected
  uint16_t           ambiguousMask;      // admins with an ambiguous result
};

class GwTelegramBot {
public:
  GwTelegramBot();

  bool begin();
  void service(); // Non-blocking polling ticker
  void applyTlsSecurity();

  bool isAuthorizedAdmin(int64_t chatId) const;
  bool isAuthorizedSender(int64_t fromUserId, int64_t chatId, bool isGroupChat = false) const;
  TgTlsStatus getTlsStatus() const { return tlsStatus; }
  bool isTlsValid() const { return (tlsStatus == TG_TLS_OK); }
  bool sendMessage(int64_t chatId, const char* text);
  TgTransportOutcome sendMessageWithOutcome(int64_t chatId, const char* text, uint32_t &outRetryAfterSec);
  static TgTransportOutcome parseTelegramApiResponse(const char* jsonResp, uint32_t &outRetryAfterSec);
  static TgTransportOutcome parseTelegramApiResponseEx(const char* jsonResp,
                                                       uint32_t &outRetryAfterSec,
                                                       int httpStatusCode = 0,
                                                       bool* outInvalidMarkup = nullptr,
                                                       bool* outParseEntityError = nullptr,
                                                       int* outTgErrorCode = nullptr);
  static size_t utf8ByteLength(const char* str);
  static bool isValidUtf8String(const char* str);
  static void truncateUtf8Safe(char* buf, size_t maxBytes);
  static bool validateKeyboardJson(const char* rawKb, bool isInline,
                                   String& outCleanMarkup, String& outErr);
  void sendMessageWithKeyboard(int64_t chatId, const char* text, const char* keyboardJson);
  bool sendMessageWithKeyboardChecked(int64_t chatId, const char* text, const char* keyboardJson);
  void sendReplyKeyboard(int64_t chatId, const char* text);
  bool broadcastAdminAlert(const char* alertText);
  bool broadcastAdminAlertDetailed(const char* alertText, TgBroadcastSummary &outSummary,
                                   uint16_t alreadyConfirmedMask = 0,
                                   uint16_t alreadyPermanentMask = 0,
                                   const char* keyboardJson = nullptr);

  // Bounded Reliable Notification Queue (R3.2.2 P0)
  bool enqueueNotification(TgNotifyEventType type, const char* dedupKey, const char* text,
                           const uint8_t* mac = nullptr, uint16_t poleId = 0,
                           uint32_t tsSec = 0, const char* reason = nullptr);
  void processNotificationQueue(uint32_t nowMs);
  void resetNotificationQueue();
  void flushNotificationOutbox();
  void loadNotificationOutbox();
  uint8_t  getNotifyQueueCount() const { return notifyQueueCount; }
  uint32_t getNotifyInsertedCount() const { return notifyInsertedCount; }
  uint32_t getNotifyDeliveredCount() const { return notifyDeliveredCount; }
  uint32_t getNotifyAmbiguousCount() const { return notifyAmbiguousCount; }
  uint32_t getNotifyFailedPermanentCount() const { return notifyFailedPermanentCount; }
  uint32_t getNotifyDedupSuppressedCount() const { return notifyDedupSuppressedCount; }
  uint32_t getNotifyOverflowDroppedCount() const { return notifyOverflowDroppedCount; }
  uint32_t getNotifyRetryCount() const { return notifyRetryCount; }
  uint32_t getRateLimitUntilMs() const { return rateLimitUntilMs; }
  void setAlertThrottleMs(uint32_t ms) { alertThrottleMs = ms; }
  uint32_t getAlertThrottleMs() const { return alertThrottleMs; }
  const TgNotifyQueueItem* getNotifyQueueItem(uint8_t idx) const {
    return (idx < GW_TG_NOTIFY_QUEUE_CAPACITY && notifyQueue[idx].active) ? &notifyQueue[idx] : nullptr;
  }

#if !defined(ARDUINO)
  typedef TgTransportOutcome (*TgMockSendFn)(int64_t chatId, const char* text, const char* parseMode, uint32_t &outRetryAfterSec);
  void setMockSendHook(TgMockSendFn fn) { mockSendHook = fn; }
  void setTestAllowlistOverride(const int64_t* ids, size_t count);
  void clearTestAllowlistOverride();
  void setMockTimeSynced(bool synced) { mockTimeSynced = synced; applyTlsSecurity(); }
  void setMockCertValid(bool valid) { mockCertValid = valid; applyTlsSecurity(); }
  void setMockSendFail(bool fail) { mockSendFail = fail; }
#endif

  // Command & Callback handlers
  void handleCommand(int64_t chatId, const char* cmdText, int64_t fromUserId = 0LL, bool isGroupChat = false);
  void handleCallback(int64_t chatId, const char* callbackData, int64_t fromUserId = 0LL, bool isGroupChat = false);

  // Interactive Quick-Reply Screen Builders
  void showMainMenu(int64_t chatId);
  void showDashboard(int64_t chatId);
  void showTopologyMenu(int64_t chatId, uint8_t page = 0);
  void showSubGatewaysMenu(int64_t chatId, uint8_t page = 0);
  void showSubGatewayDetail(int64_t chatId, uint16_t poleId);
  void showSubGatewayChildren(int64_t chatId, uint16_t poleId, uint8_t page = 0);
  void showPolesMenu(int64_t chatId, uint8_t page = 0);
  void showPoleDetail(int64_t chatId, uint16_t poleId);
  void showPoleManageMenu(int64_t chatId, uint16_t poleId);
  void showPoleFeederList(int64_t chatId, uint16_t poleId, uint8_t page = 0);
  void showFeederControlDetail(int64_t chatId, uint16_t poleId, uint8_t feederId);
  void showVoltageDashboard(int64_t chatId, uint16_t poleId = 0);
  void showFeederPoleSelectMenu(int64_t chatId, uint8_t page = 0);
  void showGridAllControlMenu(int64_t chatId);
  void showEmergencyOffConfirm(int64_t chatId);
  void showFeederDashboard(int64_t chatId, uint16_t poleId = 0);
  void showFeederGroupsMenu(int64_t chatId, uint8_t page = 0);
  void showFeederGroupDetail(int64_t chatId, uint8_t feederId);
  void showRegistrationsMenu(int64_t chatId, uint8_t page = 0);
  void showWizardPrompt(int64_t chatId, const uint8_t mac[6]);
  void showParentReassignPoleSelect(int64_t chatId, uint8_t page = 0);
  void showParentReassignMenu(int64_t chatId, uint16_t poleId, uint8_t page = 0);
  void showDeleteMenu(int64_t chatId, uint8_t page = 0);
  void showDetachConfirm(int64_t chatId, uint16_t poleId);
  void showDeleteConfirm(int64_t chatId, uint16_t poleId);
  void showConfirmAllPoles(int64_t chatId, uint8_t action);
  void showFeederScheduleMenu(int64_t chatId, uint8_t page = 0);
  void showSchedulePoleSelect(int64_t chatId, uint8_t page = 0);
  void showScheduleFeederSelect(int64_t chatId, uint16_t poleId, uint8_t page = 0);
  void showScheduleActionSelect(int64_t chatId, uint16_t poleId, uint8_t feederId);
  void showMeshTimeSync(int64_t chatId);
  void showWifiSettings(int64_t chatId);
  void showFirmwareOta(int64_t chatId);
  void showAlarmLog(int64_t chatId);
  void showSettingsMenu(int64_t chatId);

  // Feeder Naming & Persistence (50 Poles)
  const char* getFeederName(uint16_t poleId, uint8_t feederId) const;
  void setFeederName(uint16_t poleId, uint8_t feederId, const char* name);
  bool saveFeederNames();
  bool loadFeederNames();

  // Network-wide & Logical Feeder Circuit Execution
  void executeAllPolesNetworkWide(int64_t chatId, uint8_t action, uint8_t feederId = 0);
  void serviceNetworkBatch();

  bool isOnline() const { return telegramOnline; }

private:
  void checkOnlineAndNotify();
  void pollUpdates();
  void serviceTrackedCommands();

  void cmdStart(int64_t chatId);
  void cmdStatus(int64_t chatId);
  void cmdPoles(int64_t chatId, uint8_t page = 0);
  void cmdPending(int64_t chatId);
  void cmdPending(int64_t chatId, uint8_t page);
  void cmdPoleDetail(int64_t chatId, uint16_t poleId);
  void cmdFeeder(int64_t chatId, uint16_t poleId, uint8_t feederId, uint8_t action);
  void cmdGroup(int64_t chatId, uint16_t poleId, uint8_t groupMask, uint8_t action);
  void cmdAll(int64_t chatId, uint16_t poleId, uint8_t action);
  void cmdSubGwLocal(int64_t chatId, uint16_t poleId, uint8_t action);
  void cmdSubtree(int64_t chatId, uint16_t rootSubGwId, uint8_t action);
  void cmdEmergencyAllOff(int64_t chatId);
  void cmdReassignParent(int64_t chatId, uint16_t poleId, uint16_t newParentId);
  void sendDeleteDisabledNotice(int64_t chatId, uint16_t poleId = 0);
  void cmdDeletePrompt(int64_t chatId, uint16_t poleId);
  void cmdDeleteConfirm(int64_t chatId, uint16_t poleId);
  void showDeleteModeChoice(int64_t chatId, uint16_t poleId);
  void cmdTempRemoveConfirm(int64_t chatId, uint16_t poleId);
  void showPendingDetails(int64_t chatId, const uint8_t mac[6]);
  void cmdRevoked(int64_t chatId);
  void cmdRestorePrompt(int64_t chatId, const uint8_t mac[6]);
  void cmdRestoreConfirm(int64_t chatId, const uint8_t mac[6],
                         GwRestoreIdentityPolicy idPolicy = RESTORE_POLICY_ALLOCATE_NEW_ID);
  void cmdConfig(int64_t chatId, const char* args);
  void cmdWifi(int64_t chatId, const char* args);
  void cmdOta(int64_t chatId);
  void cmdAlarms(int64_t chatId);

  uint32_t lastPollMs;
  int64_t  lastUpdateId;
  char     botToken[64];
  int64_t  primaryAdminChatId;
  bool     telegramOnline;
  bool     startupNotified;
  uint32_t lastStartupNotifyMs;    // Timestamp of last startup/reconnect notification sent
  uint32_t wifiLostMs;             // millis() when Wi-Fi first dropped; 0 = currently connected
  uint32_t lastVerifyAttemptMs;
  uint32_t lastAlertBroadcastMs;
  uint32_t alertThrottleMs;
  uint32_t rateLimitUntilMs;
  uint32_t nextEventId;
  uint8_t  notifyQueueCount;
  uint32_t notifyInsertedCount;
  uint32_t notifyDeliveredCount;
  uint32_t notifyAmbiguousCount;
  uint32_t notifyFailedPermanentCount;
  uint32_t notifyDedupSuppressedCount;
  uint32_t notifyOverflowDroppedCount;
  uint32_t notifyRetryCount;
  TgNotifyQueueItem notifyQueue[GW_TG_NOTIFY_QUEUE_CAPACITY];
  // Durable outbox bookkeeping: one dirty bit per slot, persisted on flush.
  uint64_t notifyDirtyMask;
  bool     notifyMetaDirty;
  void     markNotifySlotDirty(uint8_t idx);
  void     applyTokenChangeOutboxReset();

  TgRecentCallback       recentCallbacks[GW_TG_CB_DEDUP_SIZE];
  uint8_t                recentCallbackCursor;
  TgPendingActionConfirm pendingConfirms[GW_TG_CONFIRM_SLOTS];
  uint8_t                pendingConfirmCursor;

  TgTlsStatus tlsStatus;
#if !defined(ARDUINO)
  bool mockTimeSynced;
  bool mockCertValid;
  bool mockSendFail;
#endif

#if !defined(ARDUINO)
  TgMockSendFn mockSendHook;
  bool     hasTestAllowlistOverride;
  int64_t  testAllowlist[8];
  size_t   testAllowlistCount;
#endif

  struct ActiveRegistrationWizard {
    bool     active;
    int64_t  adminChatId;
    uint8_t  mac[6];
    uint32_t startMs;
    uint8_t  currentStep; // 1 = Name, 2 = Location, 3 = Parent & Options, 4 = Review
  };

  ActiveRegistrationWizard activeWizard;

public:
  const ActiveRegistrationWizard& getActiveWizard() const { return activeWizard; }
  void resetActiveWizard() { memset(&activeWizard, 0, sizeof(activeWizard)); }
  int64_t getLastUpdateId() const { return lastUpdateId; }
  int64_t getLastReceivedUpdateId() const { return lastReceivedUpdateId; }
  int64_t getLastAcceptedUpdateId() const { return lastAcceptedUpdateId; }
  int64_t getLastProcessedUpdateId() const { return lastProcessedUpdateId; }
  void savePersistentUpdateId();
  bool recordUpdateProcessed(int64_t updId);

  const TgDiagCounters& getDiagnostics() const { return diag; }
  void resetDiagnostics();
  uint16_t getRxQueuePendingCount() const;
  uint16_t getRxStagingPendingCount() const;
  uint16_t getTxQueuePendingCount() const;
  uint16_t getTxStagingPendingCount() const;
  bool isPollingPausedForBackpressure() const;
  bool isWorkerOnline() const { return workerOnlineActive; }
  bool isStartupWebhookChecked() const { return startupWebhookChecked; }

#if !defined(ARDUINO)
  void setMockApiTransport(TgMockApiFn fn);
  void clearMockApiTransport();
  void setMockQueueCapacities(uint16_t rxCap, uint16_t txCap);
  void setMockWifiConnected(bool connected);
  bool stepMockWorkerOnlineCheck();
  bool stepMockPollAndDrain(uint32_t nowMs);
  void stepMockWorkerTx(uint32_t maxJobs = 16);
  void drainWorkerQueuesNow(uint32_t nowMs);
  bool injectRawGetUpdatesJson(const char* rawJson, int httpStatusCode = 200);
  bool flushPendingStagedUpdates(uint32_t nowMs);
#endif

#if !defined(ARDUINO)
  const char* getLastSentKeyboardJson() const { return lastSentKeyboardJson; }
  const char* getLastSentMessageText() const { return lastSentMessageText; }
  void clearLastSent() {
    lastSentKeyboardJson[0] = '\0';
    lastSentMessageText[0] = '\0';
  }

private:
  char lastSentKeyboardJson[1536];
  char lastSentMessageText[2048];
#else
  const char* getLastSentKeyboardJson() const { return ""; }
  const char* getLastSentMessageText() const { return ""; }
  void clearLastSent() {}
#endif

private:
  void applyBroadcastOutcomeToSlot(uint8_t slot, uint32_t nowMs, const TgBroadcastSummary &summary);
  void showApprovedPoleCard(int64_t chatId, uint16_t poleId, const char* displayName,
                            const char* location, uint16_t parentId, bool txOk,
                            const uint8_t mac[6] = nullptr);
  void buildDownPoleControlKeyboard(uint16_t poleId, char* outKb, size_t maxLen) const;
  void buildPendingRegAlertKeyboard(const uint8_t mac[6], char* outKb, size_t maxLen, bool isRetry = false) const;
  void escapeJsonText(const char* src, char* dst, size_t maxLen) const;
  void formatParentLabel(uint16_t parentId, char* out, size_t maxLen) const;
  const char* getPoleHealthEmoji(const RegisteredPole* p) const;
  const char* getPoleHealthLabel(const RegisteredPole* p) const;
  uint8_t countSubGwChildren(uint16_t poleId) const;
  uint16_t stepActivePoleId(uint16_t currentPoleId, int8_t delta) const;
  bool isDuplicateActionCallback(int64_t chatId, const char* cbData);
  void armActionConfirm(int64_t chatId, const char* execCb);
  bool consumeActionConfirm(int64_t chatId, const char* execCb, const char*& outErrMsg);
  void cancelActionConfirms(int64_t chatId, const char* prefix = nullptr);
  bool respondIfAlreadyRegisteredOrRevoked(int64_t chatId, const uint8_t mac[6], bool allowRetryButton = true);
  void executePendingApproval(int64_t chatId, const uint8_t mac[6]);
  void reportUnknownCallback(int64_t chatId, const char* msg);
  void reportInvalidCallbackParams(int64_t chatId);
  void appendPagedPoleRowsKb(String& kb, uint8_t startIndex, uint8_t pageSize,
                             uint8_t total, const char* cbPrefix,
                             bool withHealthEmoji) const;
  void openQuickScreen(int64_t chatId, uint8_t screenIdx);
  void sendWizardInactive(int64_t chatId);
  void cmdPingPole(int64_t chatId, uint16_t poleId, bool withNavButtons);
  bool activateWizardForPending(int64_t chatId, const uint8_t mac[6], uint8_t stepOverride);
  bool enqueueWorkerTextJob(int64_t chatId, const char* text, const char* markupKey,
                            const char* markupArrayJson, bool isReplyKeyboard, bool hasKeyboard);
  void sendActionConfirmCard(int64_t chatId, const char* execCb, const char* bodyText,
                             const char* yesBtnText, const char* cancelCb);

private:
  int64_t          lastReceivedUpdateId;
  int64_t          lastAcceptedUpdateId;
  int64_t          lastProcessedUpdateId;
  int64_t          processedUpdateRing[GW_TG_UPDATE_DEDUP_CAP];
  uint8_t          processedUpdateRingIdx;
  TgDiagCounters   diag;
  TgPendingUpdateSlot rxStaging[GW_TG_RX_STAGING_CAP];
  TgTxStagingSlot  txStaging[GW_TG_TX_STAGING_CAP];
  uint32_t         lastTxStagingRetryMs;
  uint32_t         lastRxStagingRetryMs;
  uint32_t         pollConflictBackoffUntilMs;
  bool             startupWebhookChecked;

  volatile bool    workerOnlineActive;
  volatile bool    workerWifiConnected;
  volatile uint32_t workerRateLimitUntilMs;
  uint32_t         lastSingleSendMs;
  bool             onlineCheckInFlight;
  bool             alertBatchInFlight;
  uint8_t          inflightSlots[GW_TG_GROUP_BATCH_MAX];
  uint8_t          inflightSlotCount;

  bool             isDuplicateUpdateIdLocked(int64_t uid) const;
  void             rememberProcessedUpdateIdLocked(int64_t uid);
  void             lockTgState();
  void             unlockTgState();
  void             clearWorkerStagingQueues();
  bool             sendRxToQueueRaw(const TgWorkerIncomingEvent& ev, uint32_t waitMs);
  bool             enqueueRxEvent(const TgWorkerIncomingEvent& ev, bool allowStaging,
                                  bool* outStaged = nullptr);
  bool             stageRxEvent(const TgWorkerIncomingEvent& ev);
  bool             flushRxStagingToQueue();
  bool             enqueueTxJobRaw(TgWorkerJob* job, uint32_t waitMs);
  bool             enqueueTxJob(TgWorkerJob* job, bool allowStaging);
  bool             stageTxJob(TgWorkerJob* job);
  void             flushTxStagingToQueue(uint32_t nowMs);
  bool             answerCallbackQueryImmediate(const char* callbackQueryId);
  bool             verifyOnlineAndCleanWebhook();
  bool             processGetUpdatesResponse(const char* updBody, int httpStatusCode,
                                             bool allowEnqueue);
  bool             processSingleTxJob(TgWorkerJob* job, uint32_t nowMs, bool& outRequeue);
  void             drainWorkerQueues(uint32_t nowMs);
  TgTransportOutcome sendHttpTelegram(const char* method, const char* jsonBody,
                                      String* outRespBody, uint32_t readTimeoutMs,
                                      int* outHttpStatus = nullptr,
                                      uint32_t* outRetryAfter = nullptr);

#if defined(ARDUINO)
  WiFiClientSecure client;
  TaskHandle_t     workerTaskHandle;
  QueueHandle_t    txQueue;
  QueueHandle_t    rxQueue;
  QueueHandle_t    txResultQueue;
  static void      telegramWorkerTaskTrampoline(void* param);
  void             runTelegramWorkerLoop();
  void             startWorkerIfNeeded();
#else
  struct HostTxResult {
    uint8_t            kind;
    uint8_t            slotIdx;
    TgTransportOutcome outcome;
    uint32_t           retryAfterSec;
    bool               activeOk;
  };
  TgMockApiFn      mockApiFn;
  bool             mockWifiConnected;
  uint16_t         mockRxQueueCap;
  uint16_t         mockTxQueueCap;
  TgWorkerIncomingEvent hostRxQueue[GW_TG_RX_QUEUE_CAP];
  uint16_t         hostRxHead;
  uint16_t         hostRxTail;
  uint16_t         hostRxCount;
  TgWorkerJob*     hostTxQueue[GW_TG_TX_QUEUE_CAP];
  uint16_t         hostTxHead;
  uint16_t         hostTxTail;
  uint16_t         hostTxCount;
  HostTxResult     hostTxResultQueue[GW_TG_TX_RESULT_CAP];
  uint16_t         hostTxResHead;
  uint16_t         hostTxResTail;
  uint16_t         hostTxResCount;
#endif
};

extern GwTelegramBot gwTelegram;

#endif // GW_TELEGRAM_BOT_H
