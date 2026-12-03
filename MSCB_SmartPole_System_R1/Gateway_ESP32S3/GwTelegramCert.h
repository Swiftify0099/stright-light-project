/**
 * @file GwTelegramCert.h
 * @brief Verified Production CA Trust Store for Telegram Bot HTTPS API (api.telegram.org)
 * @version 2.0.0
 *
 * Target: ESP32-S3 Gateway (WiFiClientSecure.setCACert)
 * Live Chain Audited (api.telegram.org:443 -> GoDaddy TLS Intermediate CA DV - R1v1):
 *   1. Go Daddy Root Certificate Authority - G2 (Live Telegram API Root)
 *   2. DigiCert Global Root CA
 *   3. DigiCert Global Root G2
 *   4. ISRG Root X1 (Let's Encrypt backup root)
 *
 * Zero client.setInsecure() tolerance: HTTPS fails closed without valid CA chain & NTP epoch.
 */

#ifndef GW_TELEGRAM_CERT_H
#define GW_TELEGRAM_CERT_H

#if defined(ARDUINO)
#include <Arduino.h>
#else
#ifndef PROGMEM
#define PROGMEM
#endif
#endif

extern const char TELEGRAM_CA_ROOT_CERT[];

#endif // GW_TELEGRAM_CERT_H
