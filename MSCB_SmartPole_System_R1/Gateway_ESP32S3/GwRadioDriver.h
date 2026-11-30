/**
 * @file GwRadioDriver.h
 * @brief MSCB Smart Pole Gateway - SX1278 RA-02 LoRa Radio Driver
 * @version 1.0.0
 * 
 * Hardware: ESP32-S3 FSPI Native IOMUX Pins
 *   SCK: GPIO 12, MISO: GPIO 13, MOSI: GPIO 11, NSS: GPIO 10, RST: GPIO 14, DIO0: GPIO 2
 * RF Configuration:
 *   Frequency: 433.920 MHz
 *   Bandwidth: 125 kHz
 *   Spreading Factor: SF10
 *   Coding Rate: CR 4/5
 *   Sync Word: 0x12
 *   TX Power: +8 dBm conducted (WPC G.S.R. 347(E) compliant)
 */

#ifndef GW_RADIO_DRIVER_H
#define GW_RADIO_DRIVER_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#if defined(ARDUINO)
  #include <Arduino.h>
  #include <SPI.h>
#else
  #include "../Tests/ArduinoMock.h"
#endif

#include "GwBoardPins.h"
#include "GwConfig.h"
#if __has_include("../MSCBShared/Protocol.h")
  #include "../MSCBShared/Protocol.h"
#elif __has_include(<Protocol.h>)
  #include <Protocol.h>
#else
  #include "Protocol.h"
#endif

class GwRadioDriver {
public:
  GwRadioDriver();

  bool begin();
  bool reinitIfUnavailable(uint32_t minIntervalMs = 5000);
  void resetRadio();
  bool isDetected() const { return radioDetected; }
  bool isRxReady() const { return radioDetected && rxReady; }
  bool isTxReady() const { return radioDetected && txReady; }
  uint8_t getVersionRegister() const { return lastVersionReg; }

  // Packet Transmission & Reception
  bool sendPacket(const MeshWireFrame &frame);
  bool receivePacket(MeshWireFrame &outFrame, int16_t &outRssi, int8_t &outSnr);
  bool hasPacket();

  // Statistics
  uint32_t getPacketsTx() const { return packetsTx; }
  uint32_t getPacketsRx() const { return packetsRx; }
  uint32_t getCrcErrors() const { return crcErrors; }
  uint32_t getTxFailures() const { return txFailures; }
  uint32_t getDio0FallbackHits() const { return dio0FallbackHits; }
  int16_t  getLastRssi() const { return lastRssi; }
  int8_t   getLastSnr() const { return lastSnr; }

  // Direct Register Access (SPI)
  uint8_t readRegister(uint8_t address);
  void writeRegister(uint8_t address, uint8_t value);

  // Set standby or receive mode
  void setModeStandby();
  void setModeRxContinuous();
  void setModeSleep();

#if !defined(ARDUINO)
  void setRadioDetected(bool d) {
    radioDetected = d;
    rxReady = d;
    txReady = d;
    lastVersionReg = d ? 0x12 : mockVersionReg;
  }
  void setForceTxFail(bool f) { forceTxFail = f; }
  void setMockVersionReg(uint8_t v) {
    mockVersionReg = v;
    lastVersionReg = v;
    if (v != 0x12) {
      radioDetected = false;
      rxReady = false;
      txReady = false;
    }
  }
  void clearCapturedTx() {
    capTxHead = 0;
    capTxTail = 0;
    capTxCount = 0;
  }
  uint8_t getCapturedTxCount() const { return capTxCount; }
  bool popCapturedTx(MeshWireFrame &outFrame) {
    if (capTxCount == 0) return false;
    outFrame = capTxQueue[capTxHead];
    capTxHead = (uint8_t)((capTxHead + 1) % CAP_TX_QUEUE_SIZE);
    capTxCount--;
    return true;
  }
#endif

private:
  bool     radioDetected;
  bool     rxReady;
  bool     txReady;
  bool     spiInitialized;
  uint8_t  lastVersionReg;
#if !defined(ARDUINO)
  bool     forceTxFail;
  uint8_t  mockVersionReg;
  static const uint8_t CAP_TX_QUEUE_SIZE = 12;
  MeshWireFrame capTxQueue[CAP_TX_QUEUE_SIZE];
  uint8_t  capTxHead;
  uint8_t  capTxTail;
  uint8_t  capTxCount;
#endif
  uint32_t packetsTx;
  uint32_t packetsRx;
  uint32_t crcErrors;
  uint32_t txFailures;
  uint32_t dio0FallbackHits;
  uint32_t lastReinitAttemptMs;
  uint32_t lastIrqPollMs;
  uint8_t  consecutiveTxTimeouts;
  int16_t  lastRssi;
  int8_t   lastSnr;

#if defined(ARDUINO)
  SPIClass loraSpi;
#endif
};

extern GwRadioDriver gwRadio;

#endif // GW_RADIO_DRIVER_H
