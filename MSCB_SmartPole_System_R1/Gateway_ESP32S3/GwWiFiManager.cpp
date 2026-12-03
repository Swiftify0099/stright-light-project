/**
 * @file GwWiFiManager.cpp
 * @brief MSCB Smart Pole Gateway - Wi-Fi Station Manager with Safe Non-Destructive Rollback Implementation
 * @version 1.0.0
 */

#include "GwWiFiManager.h"
#include "GwTelegramCert.h"
#include <string.h>

const char TELEGRAM_CA_ROOT_CERT[] PROGMEM =
/* Go Daddy Root CA - G2 | SHA-256: 45140B3247EB9CC8C5B4F0D7B53091F73292089E6E5A63E2749DD3ACA9198EDA */
"-----BEGIN CERTIFICATE-----\n"
"MIIDxTCCAq2gAwIBAgIBADANBgkqhkiG9w0BAQsFADCBgzELMAkGA1UEBhMCVVMx\n"
"EDAOBgNVBAgTB0FyaXpvbmExEzARBgNVBAcTClNjb3R0c2RhbGUxGjAYBgNVBAoT\n"
"EUdvRGFkZHkuY29tLCBJbmMuMTEwLwYDVQQDEyhHbyBEYWRkeSBSb290IENlcnRp\n"
"ZmljYXRlIEF1dGhvcml0eSAtIEcyMB4XDTA5MDkwMTAwMDAwMFoXDTM3MTIzMTIz\n"
"NTk1OVowgYMxCzAJBgNVBAYTAlVTMRAwDgYDVQQIEwdBcml6b25hMRMwEQYDVQQH\n"
"EwpTY290dHNkYWxlMRowGAYDVQQKExFHb0RhZGR5LmNvbSwgSW5jLjExMC8GA1UE\n"
"AxMoR28gRGFkZHkgUm9vdCBDZXJ0aWZpY2F0ZSBBdXRob3JpdHkgLSBHMjCCASIw\n"
"DQYJKoZIhvcNAQEBBQADggEPADCCAQoCggEBAL9xYgjx+lk09xvJGKP3gElY6SKD\n"
"E6bFIEMBO4Tx5oVJnyfq9oQbTqC023CYxzIBsQU+B07u9PpPL1kwIuerGVZr4oAH\n"
"/PMWdYA5UXvl+TW2dE6pjYIT5LY/qQOD+qK+ihVqf94Lw7YZFAXK6sOoBJQ7Rnwy\n"
"DfMAZiLIjWltNowRGLfTshxgtDj6AozO091GB94KPutdfMh8+7ArU6SSYmlRJQVh\n"
"GkSBjCypQ5Yj36w6gZoOKcUcqeldHraenjAKOc7xiID7S13MMuyFYkMlNAJWJwGR\n"
"tDtwKj9useiciAF9n9T521NtYJ2/LOdYq7hfRvzOxBsDPAnrSTFcaUaz4EcCAwEA\n"
"AaNCMEAwDwYDVR0TAQH/BAUwAwEB/zAOBgNVHQ8BAf8EBAMCAQYwHQYDVR0OBBYE\n"
"FDqahQcQZyi27/a9BUFuIMGU2g/eMA0GCSqGSIb3DQEBCwUAA4IBAQCZ21151fmX\n"
"WWcDYfF+OwYxdS2hII5PZYe096acvNjpL9DbWu7PdIxztDhC2gV7+AJ1uP2lsdeu\n"
"9tfeE8tTEH6KRtGX+rcuKxGrkLAngPnon1rpN5+r5N9ss4UXnT3ZJE95kTXWXwTr\n"
"gIOrmgIttRD02JDHBHNA7XIloKmf7J6raBKZV8aPEjoJpL1E/QYVN8Gb5DKj7Tjo\n"
"2GTzLH4U/ALqn83/B2gX2yKQOC16jdFU8WnjXzPKej17CuPKf1855eJ1usV2GDPO\n"
"LPAvTK33sefOT6jEm0pUBsV/fdUID+Ic/n4XuKxe9tQWskMJDE32p2u0mYRlynqI\n"
"4uJEvlz36hz1\n"
"-----END CERTIFICATE-----\n"
/* DigiCert Global Root CA | SHA-256: 4348A0E9444C78CB265E058D5E8944B4D84F9662BD26DB257F8934A443C70161 */
"-----BEGIN CERTIFICATE-----\n"
"MIIDrzCCApegAwIBAgIQCDvgVpBCRrGhdWrJWZHHSjANBgkqhkiG9w0BAQUFADBh\n"
"MQswCQYDVQQGEwJVUzEVMBMGA1UEChMMRGlnaUNlcnQgSW5jMRkwFwYDVQQLExB3\n"
"d3cuZGlnaWNlcnQuY29tMSAwHgYDVQQDExdEaWdpQ2VydCBHbG9iYWwgUm9vdCBD\n"
"QTAeFw0wNjExMTAwMDAwMDBaFw0zMTExMTAwMDAwMDBaMGExCzAJBgNVBAYTAlVT\n"
"MRUwEwYDVQQKEwxEaWdpQ2VydCBJbmMxGTAXBgNVBAsTEHd3dy5kaWdpY2VydC5j\n"
"b20xIDAeBgNVBAMTF0RpZ2lDZXJ0IEdsb2JhbCBSb290IENBMIIBIjANBgkqhkiG\n"
"9w0BAQEFAAOCAQ8AMIIBCgKCAQEA4jvhEXLeqKTTo1eqUKKPC3eQyaKl7hLOllsB\n"
"CSDMAZOnTjC3U/dDxGkAV53ijSLdhwZAAIEJzs4bg7/fzTtxRuLWZscFs3YnFo97\n"
"nh6Vfe63SKMI2tavegw5BmV/Sl0fvBf4q77uKNd0f3p4mVmFaG5cIzJLv07A6Fpt\n"
"43C/dxC//AH2hdmoRBBYMql1GNXRor5H4idq9Joz+EkIYIvUX7Q6hL+hqkpMfT7P\n"
"T19sdl6gSzeRntwi5m3OFBqOasv+zbMUZBfHWymeMr/y7vrTC0LUq7dBMtoM1O/4\n"
"gdW7jVg/tRvoSSiicNoxBN33shbyTApOB6jtSj1etX+jkMOvJwIDAQABo2MwYTAO\n"
"BgNVHQ8BAf8EBAMCAYYwDwYDVR0TAQH/BAUwAwEB/zAdBgNVHQ4EFgQUA95QNVbR\n"
"TLtm8KPiGxvDl7I90VUwHwYDVR0jBBgwFoAUA95QNVbRTLtm8KPiGxvDl7I90VUw\n"
"DQYJKoZIhvcNAQEFBQADggEBAMucN6pIExIK+t1EnE9SsPTfrgT1eXkIoyQY/Esr\n"
"hMAtudXH/vTBH1jLuG2cenTnmCmrEbXjcKChzUyImZOMkXDiqw8cvpOp/2PV5Adg\n"
"06O/nVsJ8dWO41P0jmP6P6fbtGbfYmbW0W5BjfIttep3Sp+dWOIrWcBAI+0tKIJF\n"
"PnlUkiaY4IBIqDfv8NZ5YBberOgOzW6sRBc4L0na4UU+Krk2U886UAb3LujEV0ls\n"
"YSEY1QSteDwsOoBrp+uvFRTp2InBuThs4pFsiv9kuXclVzDAGySj4dzp30d8tbQk\n"
"CAUw7C29C79Fv1C5qfPrmAESrciIxpg0X40KPMbp1ZWVbd4=\n"
"-----END CERTIFICATE-----\n"
/* DigiCert Global Root G2 | SHA-256: CB3CCBB76031E5E0138F8DD39A23F9DE47FFC35E43C1144CEA27D46A5AB1CB5F */
"-----BEGIN CERTIFICATE-----\n"
"MIIDjjCCAnagAwIBAgIQAzrx5qcRqaC7KGSxHQn65TANBgkqhkiG9w0BAQsFADBh\n"
"MQswCQYDVQQGEwJVUzEVMBMGA1UEChMMRGlnaUNlcnQgSW5jMRkwFwYDVQQLExB3\n"
"d3cuZGlnaWNlcnQuY29tMSAwHgYDVQQDExdEaWdpQ2VydCBHbG9iYWwgUm9vdCBH\n"
"MjAeFw0xMzA4MDExMjAwMDBaFw0zODAxMTUxMjAwMDBaMGExCzAJBgNVBAYTAlVT\n"
"MRUwEwYDVQQKEwxEaWdpQ2VydCBJbmMxGTAXBgNVBAsTEHd3dy5kaWdpY2VydC5j\n"
"b20xIDAeBgNVBAMTF0RpZ2lDZXJ0IEdsb2JhbCBSb290IEcyMIIBIjANBgkqhkiG\n"
"9w0BAQEFAAOCAQ8AMIIBCgKCAQEAuzfNNNx7a8myaJCtSnX/RrohCgiN9RlUyfuI\n"
"2/Ou8jqJkTx65qsGGmvPrC3oXgkkRLpimn7Wo6h+4FR1IAWsULecYxpsMNzaHxmx\n"
"1x7e/dfgy5SDN67sH0NO3Xss0r0upS/kqbitOtSZpLYl6ZtrAGCSYP9PIUkY92eQ\n"
"q2EGnI/yuum06ZIya7XzV+hdG82MHauVBJVJ8zUtluNJbd134/tJS7SsVQepj5Wz\n"
"tCO7TG1F8PapspUwtP1MVYwnSlcUfIKdzXOS0xZKBgyMUNGPHgm+F6HmIcr9g+UQ\n"
"vIOlCsRnKPZzFBQ9RnbDhxSJITRNrw9FDKZJobq7nMWxM4MphQIDAQABo0IwQDAP\n"
"BgNVHRMBAf8EBTADAQH/MA4GA1UdDwEB/wQEAwIBhjAdBgNVHQ4EFgQUTiJUIBiV\n"
"5uNu5g/6+rkS7QYXjzkwDQYJKoZIhvcNAQELBQADggEBAGBnKJRvDkhj6zHd6mcY\n"
"1Yl9PMWLSn/pvtsrF9+wX3N3KjITOYFnQoQj8kVnNeyIv/iPsGEMNKSuIEyExtv4\n"
"NeF22d+mQrvHRAiGfzZ0JFrabA0UWTW98kndth/Jsw1HKj2ZL7tcu7XUIOGZX1NG\n"
"Fdtom/DzMNU+MeKNhJ7jitralj41E6Vf8PlwUHBHQRFXGU7Aj64GxJUTFy8bJZ91\n"
"8rGOmaFvE7FBcf6IKshPECBV1/MUReXgRPTqh5Uykw7+U0b6LJ3/iyK5S9kJRaTe\n"
"pLiaWN0bfVKfjllDiIGknibVb63dDcY3fe0Dkhvld1927jyNxF1WW6LZZm6zNTfl\n"
"MrY=\n"
"-----END CERTIFICATE-----\n"
/* ISRG Root X1 | SHA-256: 96BCEC06264976F37460779ACF28C5A7CFE8A3C0AAE11A8FFCEE05C0BDDF08C6 */
"-----BEGIN CERTIFICATE-----\n"
"MIIFazCCA1OgAwIBAgIRAIIQz7DSQONZRGPgu2OCiwAwDQYJKoZIhvcNAQELBQAw\n"
"TzELMAkGA1UEBhMCVVMxKTAnBgNVBAoTIEludGVybmV0IFNlY3VyaXR5IFJlc2Vh\n"
"cmNoIEdyb3VwMRUwEwYDVQQDEwxJU1JHIFJvb3QgWDEwHhcNMTUwNjA0MTEwNDM4\n"
"WhcNMzUwNjA0MTEwNDM4WjBPMQswCQYDVQQGEwJVUzEpMCcGA1UEChMgSW50ZXJu\n"
"ZXQgU2VjdXJpdHkgUmVzZWFyY2ggR3JvdXAxFTATBgNVBAMTDElTUkcgUm9vdCBY\n"
"MTCCAiIwDQYJKoZIhvcNAQEBBQADggIPADCCAgoCggIBAK3oJHP0FDfzm54rVygc\n"
"h77ct984kIxuPOZXoHj3dcKi/vVqbvYATyjb3miGbESTtrFj/RQSa78f0uoxmyF+\n"
"0TM8ukj13Xnfs7j/EvEhmkvBioZxaUpmZmyPfjxwv60pIgbz5MDmgK7iS4+3mX6U\n"
"A5/TR5d8mUgjU+g4rk8Kb4Mu0UlXjIB0ttov0DiNewNwIRt18jA8+o+u3dpjq+sW\n"
"T8KOEUt+zwvo/7V3LvSye0rgTBIlDHCNAymg4VMk7BPZ7hm/ELNKjD+Jo2FR3qyH\n"
"B5T0Y3HsLuJvW5iB4YlcNHlsdu87kGJ55tukmi8mxdAQ4Q7e2RCOFvu396j3x+UC\n"
"B5iPNgiV5+I3lg02dZ77DnKxHZu8A/lJBdiB3QW0KtZB6awBdpUKD9jf1b0SHzUv\n"
"KBds0pjBqAlkd25HN7rOrFleaJ1/ctaJxQZBKT5ZPt0m9STJEadao0xAH0ahmbWn\n"
"OlFuhjuefXKnEgV4We0+UXgVCwOPjdAvBbI+e0ocS3MFEvzG6uBQE3xDk3SzynTn\n"
"jh8BCNAw1FtxNrQHusEwMFxIt4I7mKZ9YIqioymCzLq9gwQbooMDQaHWBfEbwrbw\n"
"qHyGO0aoSCqI3Haadr8faqU9GY/rOPNk3sgrDQoo//fb4hVC1CLQJ13hef4Y53CI\n"
"rU7m2Ys6xt0nUW7/vGT1M0NPAgMBAAGjQjBAMA4GA1UdDwEB/wQEAwIBBjAPBgNV\n"
"HRMBAf8EBTADAQH/MB0GA1UdDgQWBBR5tFnme7bl5AFzgAiIyBpY9umbbjANBgkq\n"
"hkiG9w0BAQsFAAOCAgEAVR9YqbyyqFDQDLHYGmkgJykIrGF1XIpu+ILlaS/V9lZL\n"
"ubhzEFnTIZd+50xx+7LSYK05qAvqFyFWhfFQDlnrzuBZ6brJFe+GnY+EgPbk6ZGQ\n"
"3BebYhtF8GaV0nxvwuo77x/Py9auJ/GpsMiu/X1+mvoiBOv/2X/qkSsisRcOj/KK\n"
"NFtY2PwByVS5uCbMiogziUwthDyC3+6WVwW6LLv3xLfHTjuCvjHIInNzktHCgKQ5\n"
"ORAzI4JMPJ+GslWYHb4phowim57iaztXOoJwTdwJx4nLCgdNbOhdjsnvzqvHu7Ur\n"
"TkXWStAmzOVyyghqpZXjFaH3pO3JLF+l+/+sKAIuvtd7u+Nxe5AW0wdeRlN8NwdC\n"
"jNPElpzVmbUq4JUagEiuTDkHzsxHpFKVK7q4+63SM1N95R1NbdWhscdCb+ZAJzVc\n"
"oyi3B43njTOQ5yOf+1CceWxG1bQVs5ZufpsMljq4Ui0/1lvh+wjChP4kqKOJ2qxq\n"
"4RgqsahDYVvTH9w7jXbyLeiNdd8XM2w9U/t7y0Ff/9yi0GE44Za4rF2LN9d11TPA\n"
"mRGunUHBcnWEvgJBQl9nJEiU0Zsnvgc/ubhPgXRR4Xq37Z0j4r7g1SgEEzwxA57d\n"
"emyPxgcYxn/eR44/KJ4EBs+lVDR3veyJm+kXQ99b21/+jh5Xos1AnX5iItreGCc=\n"
"-----END CERTIFICATE-----\n";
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
