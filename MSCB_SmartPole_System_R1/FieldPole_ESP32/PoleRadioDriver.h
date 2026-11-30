/**
 * @file PoleRadioDriver.h
 * @brief MSCB Smart Pole Node - SX1278 RA-02 LoRa Radio Driver
 * @version 1.0.0
 * 
 * Target Board: Classic ESP32-WROOM-32 (VSPI)
 * Pins: SCK 18, MISO 19, MOSI 23, NSS 5, RST 14, DIO0 4
 * RF Configuration:
 *   Frequency: 433.920 MHz
 *   Bandwidth: 125 kHz
 *   Spreading Factor: SF10
 *   Coding Rate: CR 4/5
 *   Sync Word: 0x12
 *   TX Power: +8 dBm conducted (WPC G.S.R. 347(E) compliant)
 */

#ifndef POLE_RADIO_DRIVER_H
#define POLE_RADIO_DRIVER_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#if defined(ARDUINO)
  #include <Arduino.h>
  #include <SPI.h>
#else
  #include "../Tests/ArduinoMock.h"
#endif

#include "PoleBoardPins.h"
#include "PoleConfig.h"
#if __has_include("../MSCBShared/Protocol.h")
  #include "../MSCBShared/Protocol.h"
#elif __has_include(<Protocol.h>)
  #include <Protocol.h>
#else
  #include "Protocol.h"
#endif

class PoleRadioDriver {
public:
  PoleRadioDriver();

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

  void setModeStandby();
  void setModeRxContinuous();
  void setModeSleep();

  // Dynamic Pin Configuration (Option A)
  void configurePins(uint8_t nss, uint8_t rst, uint8_t dio0);
  uint8_t getNssPin() const { return pinNss; }
  uint8_t getRstPin() const { return pinRst; }
  uint8_t getDio0Pin() const { return pinDio0; }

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
  uint8_t  pinNss;
  uint8_t  pinRst;
  uint8_t  pinDio0;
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
};

extern PoleRadioDriver poleRadio;

#endif // POLE_RADIO_DRIVER_H
