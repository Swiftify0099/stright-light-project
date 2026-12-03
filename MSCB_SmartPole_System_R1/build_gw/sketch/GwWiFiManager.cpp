#line 1 "C:\\Users\\panka\\OneDrive\\Desktop\\PS\\MSCB_SmartPole_System_R1\\Gateway_ESP32S3\\GwWiFiManager.cpp"
/**
 * @file GwWiFiManager.cpp
 * @brief MSCB Smart Pole Gateway - Wi-Fi Station Manager with Safe Non-Destructive Rollback Implementation
 * @version 1.0.0
 */

#include "GwWiFiManager.h"
#include "GwTelegramCert.h"
#include <string.h>

#if defined(ARDUINO)
  #include <WiFiClientSecure.h>
#endif

static uint32_t computeCredHash(const char* ssid, const char* pass) {
  uint32_t h = 2166136261UL;
  if (ssid) {
    for (const char* p = ssid; *p; ++p) {
      h ^= (uint8_t)(*p);
      h *= 16777619UL;
    }
  }
  h ^= 0xFFU;
  h *= 16777619UL;
  if (pass) {
    for (const char* p = pass; *p; ++p) {
      h ^= (uint8_t)(*p);
      h *= 16777619UL;
    }
  }
  return (h == 0UL) ? 1UL : h;
}

static bool isUnconfiguredSsid(const char* ssid) {
  return (!ssid || strlen(ssid) == 0 ||
          strcmp(ssid, "CONFIGURE_YOUR_SSID_IN_PRIVATE_CONFIG") == 0 ||
          strcmp(ssid, "YOUR_WIFI_SSID") == 0);
}

GwWiFiManager gwWifi;

GwWiFiManager::GwWiFiManager() :
  state(WIFI_STATE_DISCONNECTED),
  connectStartTimeMs(0),
  lastReconnectAttemptMs(0),
  lastReachabilityCheckMs(0),
  fallbackApStartMs(0),
  reconnectFailures(0),
  internetVerified(false)
{
  memset(activeSsid, 0, sizeof(activeSsid));
  memset(activePass, 0, sizeof(activePass));
  memset(stagingSsid, 0, sizeof(stagingSsid));
  memset(stagingPass, 0, sizeof(stagingPass));
}

bool GwWiFiManager::begin() {
  reconnectFailures = 0;
  lastReconnectAttemptMs = millis();
  lastReachabilityCheckMs = 0;
  fallbackApStartMs = 0;
  internetVerified = false;

#if defined(ARDUINO)
  prefs.begin("mscb_wifi", false);
  if (!isUnconfiguredSsid(MSCB_WIFI_SSID)) {
    uint32_t compiledHash = computeCredHash(MSCB_WIFI_SSID, MSCB_WIFI_PASS);
    uint32_t savedProvHash = prefs.getUInt("prov_hash", 0);
    if (savedProvHash != compiledHash) {
      // Newly flashed GwSecrets.h / GwConfig.h credentials supersede stale NVS cache
      prefs.remove("ssid");
      prefs.remove("pass");
      prefs.putUInt("prov_hash", compiledHash);
      Serial.printf("[WIFI] Applied flashed credentials for SSID '%s'.\n", MSCB_WIFI_SSID);
    }
  }
  String storedSsid = prefs.getString("ssid", MSCB_WIFI_SSID);
  String storedPass = prefs.getString("pass", MSCB_WIFI_PASS);
  prefs.end();

  SAFE_STRCPY(activeSsid, storedSsid.c_str());
  SAFE_STRCPY(activePass, storedPass.c_str());

  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.setScanMethod(WIFI_ALL_CHANNEL_SCAN);
  WiFi.setAutoReconnect(true);
#else
  SAFE_STRCPY(activeSsid, MSCB_WIFI_SSID);
  SAFE_STRCPY(activePass, MSCB_WIFI_PASS);
#endif

  reconnectStation();
  return true;
}

void GwWiFiManager::reconnectStation() {
  if (isUnconfiguredSsid(activeSsid)) {
    state = WIFI_STATE_DISCONNECTED;
    lastReconnectAttemptMs = millis();
    return;
  }

#if defined(ARDUINO)
  if ((WiFi.getMode() & WIFI_MODE_AP) != 0) {
    WiFi.softAPdisconnect(true);
  }
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.setScanMethod(WIFI_ALL_CHANNEL_SCAN);
  WiFi.disconnect(false);
  WiFi.begin(activeSsid, activePass);
  Serial.printf("[WIFI] Connecting to SSID '%s' (attempt %u/5)...\n",
                activeSsid, (unsigned)(reconnectFailures + 1));
#endif

  state = WIFI_STATE_CONNECTING;
  connectStartTimeMs = millis();
  lastReachabilityCheckMs = 0;
  internetVerified = false;
}

bool GwWiFiManager::requestCredentialUpdate(const char* newSsid, const char* newPassword) {
  if (!newSsid || strlen(newSsid) == 0) return false;
  if (!newPassword || strlen(newPassword) < 8) return false;

  // Staging credentials without erasing current NVS
  SAFE_STRCPY(stagingSsid, newSsid);
  SAFE_STRCPY(stagingPass, newPassword);

  state = WIFI_STATE_TESTING_NEW_CRED;
  connectStartTimeMs = millis();
  lastReachabilityCheckMs = 0;
  internetVerified = false;

#if defined(ARDUINO)
  if ((WiFi.getMode() & WIFI_MODE_AP) != 0) {
    WiFi.softAPdisconnect(true);
  }
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.disconnect(false);
  WiFi.begin(stagingSsid, stagingPass);
  Serial.printf("[WIFI] Testing candidate SSID '%s'...\n", stagingSsid);
#endif

  return true;
}

bool GwWiFiManager::verifyInternetReachability() {
#if defined(ARDUINO)
  // Check IP assignment
  if (WiFi.status() != WL_CONNECTED) return false;

  // Test DNS resolution for api.telegram.org
  IPAddress telegramIp;
  if (WiFi.hostByName("api.telegram.org", telegramIp) != 1) {
    return false;
  }

  // If NTP time is synchronized, strictly enforce CA-verified TLS handshake to api.telegram.org
  // (never silently bypass TLS verification to DNS success once clock is valid!)
  time_t nowEpoch = time(nullptr);
  if (nowEpoch >= 1700000000L) {
    WiFiClientSecure testClient;
    testClient.setTimeout(2500);
    testClient.setCACert(TELEGRAM_CA_ROOT_CERT);
    if (testClient.connect("api.telegram.org", 443)) {
      testClient.stop();
      return true;
    }
    return false;
  }

  // Prior to initial NTP sync, allow verified DNS resolution so SNTP can complete first
  if (telegramIp[0] != 0 && telegramIp[0] != 255) {
    return true;
  }
  return false;
#else
  return true;
#endif
}

void GwWiFiManager::commitCredentials(const char* ssid, const char* pass) {
#if defined(ARDUINO)
  prefs.begin("mscb_wifi", false);
  prefs.putString("ssid", ssid);
  prefs.putString("pass", pass);
  prefs.end();
#endif
  SAFE_STRCPY(activeSsid, ssid);
  SAFE_STRCPY(activePass, pass);
  reconnectFailures = 0;
}

void GwWiFiManager::startFallbackAp() {
#if defined(ARDUINO)
  WiFi.disconnect(false);
  WiFi.mode(WIFI_AP);
  WiFi.softAP("MSCB_GATEWAY_RECOVERY", "MscbRecovery2026!");
  Serial.println(F("[WIFI] ⚠️ Entered FALLBACK_AP (MSCB_GATEWAY_RECOVERY). Will retry station mode in 60s if idle."));
#endif
  fallbackApStartMs = millis();
  state = WIFI_STATE_FALLBACK_AP;
}

void GwWiFiManager::service() {
  uint32_t now = millis();

  switch (state) {
    case WIFI_STATE_CONNECTED: {
#if defined(ARDUINO)
      if (WiFi.status() != WL_CONNECTED) {
        Serial.printf("[WIFI] ⚠️ Lost connection to '%s' (wl_status=%d). Reconnecting...\n",
                      activeSsid, (int)WiFi.status());
        state = WIFI_STATE_CONNECTING;
        connectStartTimeMs = now;
        lastReachabilityCheckMs = 0;
        internetVerified = false;
      } else if (!internetVerified && (now - lastReachabilityCheckMs) >= 15000UL) {
        lastReachabilityCheckMs = now;
        if (verifyInternetReachability()) {
          internetVerified = true;
          Serial.println(F("[WIFI] ✅ Internet & Telegram API reachability verified."));
        }
      }
#endif
      break;
    }

    case WIFI_STATE_CONNECTING: {
#if defined(ARDUINO)
      if (WiFi.status() == WL_CONNECTED) {
        if (lastReachabilityCheckMs == 0 || (now - lastReachabilityCheckMs) >= 2000UL) {
          lastReachabilityCheckMs = now;
          if (verifyInternetReachability()) {
            state = WIFI_STATE_CONNECTED;
            internetVerified = true;
            reconnectFailures = 0;
            Serial.printf("[WIFI] ✅ Connected! SSID='%s' IP=%s RSSI=%d dBm\n",
                          activeSsid, getLocalIp(), getRssi());
            break;
          }
        }
        if (now - connectStartTimeMs > 20000UL) {
          // Associated with hotspot & assigned IP; allow SNTP/Telegram retry loops to continue
          state = WIFI_STATE_CONNECTED;
          internetVerified = false;
          reconnectFailures = 0;
          lastReachabilityCheckMs = now;
          Serial.printf("[WIFI] ⚠️ Connected to '%s' (IP=%s, RSSI=%d dBm), DNS/Telegram pending.\n",
                        activeSsid, getLocalIp(), getRssi());
        }
      } else if (now - connectStartTimeMs > 20000UL) {
        // Connection timeout
        reconnectFailures++;
        Serial.printf("[WIFI] ⚠️ Connect timeout to '%s' (wl_status=%d, failure %u/5)\n",
                      activeSsid, (int)WiFi.status(), (unsigned)reconnectFailures);
        if (reconnectFailures >= 5) {
          startFallbackAp();
        } else {
          state = WIFI_STATE_DISCONNECTED;
          lastReconnectAttemptMs = now;
        }
      }
#else
      state = WIFI_STATE_CONNECTED;
      internetVerified = true;
#endif
      break;
    }

    case WIFI_STATE_TESTING_NEW_CRED: {
#if defined(ARDUINO)
      bool verified = false;
      if (WiFi.status() == WL_CONNECTED &&
          (lastReachabilityCheckMs == 0 || (now - lastReachabilityCheckMs) >= 2000UL)) {
        lastReachabilityCheckMs = now;
        if (verifyInternetReachability()) {
          commitCredentials(stagingSsid, stagingPass);
          state = WIFI_STATE_CONNECTED;
          internetVerified = true;
          verified = true;
          Serial.printf("[WIFI] ✅ Candidate SSID '%s' verified and saved.\n", activeSsid);
        }
      }
      if (!verified && (now - connectStartTimeMs > 18000UL)) {
        // Validation failed! ROLLBACK TO PREVIOUS KNOWN-GOOD CREDENTIALS
        Serial.printf("[WIFI] ⚠️ Candidate SSID '%s' failed; rolling back to '%s'.\n",
                      stagingSsid, activeSsid);
        state = WIFI_STATE_ROLLING_BACK;
        WiFi.disconnect(false);
        WiFi.begin(activeSsid, activePass);
        connectStartTimeMs = now;
        lastReachabilityCheckMs = 0;
      }
#else
      commitCredentials(stagingSsid, stagingPass);
      state = WIFI_STATE_CONNECTED;
      internetVerified = true;
#endif
      break;
    }

    case WIFI_STATE_ROLLING_BACK: {
#if defined(ARDUINO)
      if (WiFi.status() == WL_CONNECTED) {
        state = WIFI_STATE_CONNECTED;
        lastReachabilityCheckMs = now;
        internetVerified = verifyInternetReachability();
      } else if (now - connectStartTimeMs > 20000UL) {
        startFallbackAp();
      }
#else
      state = WIFI_STATE_CONNECTED;
#endif
      break;
    }

    case WIFI_STATE_DISCONNECTED: {
      if (now - lastReconnectAttemptMs > GW_WIFI_RECONNECT_INTERVAL_MS) {
        reconnectStation();
      }
      break;
    }

    case WIFI_STATE_FALLBACK_AP: {
#if defined(ARDUINO)
      if (!isUnconfiguredSsid(activeSsid) &&
          WiFi.softAPgetStationNum() == 0 &&
          (now - fallbackApStartMs >= 60000UL)) {
        Serial.printf("[WIFI] Retrying hotspot '%s' from FALLBACK_AP...\n", activeSsid);
        reconnectFailures = 0;
        reconnectStation();
      }
#endif
      break;
    }
  }
}

bool GwWiFiManager::isConnected() const {
#if defined(ARDUINO)
  return (state == WIFI_STATE_CONNECTED && WiFi.status() == WL_CONNECTED);
#else
  return (state == WIFI_STATE_CONNECTED);
#endif
}

int8_t GwWiFiManager::getRssi() const {
#if defined(ARDUINO)
  return (WiFi.status() == WL_CONNECTED) ? (int8_t)WiFi.RSSI() : -127;
#else
  return -65;
#endif
}

const char* GwWiFiManager::getLocalIp() const {
#if defined(ARDUINO)
  static char ipStr[16];
  if (WiFi.status() == WL_CONNECTED) {
    snprintf(ipStr, sizeof(ipStr), "%s", WiFi.localIP().toString().c_str());
  } else {
    snprintf(ipStr, sizeof(ipStr), "0.0.0.0");
  }
  return ipStr;
#else
  return "192.168.1.100";
#endif
}
