# MSCB Smart Pole R3.4 — Metrology, Actuation Safety & Electrical Status Report

## 1. Zero-Synthetic-Data Hardware Truth Policy

Across Field Pole firmware (`PoleMetrology.cpp`) and Gateway UI (`GwTgScreens.cpp::showVoltageDashboard`, `showPoleDetail`, `service()` electrical fault notifications), missing, uncalibrated, or disconnected SPI ADS131M08 / CT / voltage channels strictly report explicit `MEAS_UNAVAILABLE` / `UNAVAILABLE (No CT Hardware)` / `SENSOR UNAVAILABLE` / `[ADC Not Connected]` states — zero fabricated 230 VAC or 50.00 Hz placeholders exist anywhere in production paths.

Verified by `test_r1_metrology_no_fake_data` (`25/25 PASS`), `test_task1_zmct103c_metrology`, `test_task3_zmpt101b_metrology`, `test_task4_zmpt101b_frontend`, and `test_r3_4_button_manifest_acceptance`.

---

## 2. Production Lock & Relay Hardware Interlocks (`MSCB_RELAYS_LOCKED_DISABLED == 1`)

- **Default Production State**: `MSCB_RELAYS_LOCKED_DISABLED` remains **1** (`ON` relay actuation hardware-locked OFF until qualified bench/field electrical sign-off).
- **Precedence Fix in `PoleFeederManager::executeFeederSwitch()` (`L245-248`)**:
  1. Revoked / unregistered / per-feeder deactivated check -> `FEEDER_ACK_REJECTED_LOCKED`.
  2. Active Emergency Stop check (`poleActuators.isEmergencyActive() || getDriverState() == ACTUATOR_STATE_EMERGENCY_STOP`) -> **`FEEDER_ACK_REJECTED_FAULT`** (fixed in R3.4 ahead of generic ready check).
  3. Actuator boot diagnostics -> `FEEDER_ACK_HARDWARE_FAULT`.
  4. Centralized safety lock (`MSCB_RELAYS_LOCKED_DISABLED == 1`) -> **`FEEDER_ACK_REJECTED_LOCKED`**.
  5. Hardware MCB trip interlock -> `FEEDER_ACK_MCB_TRIPPED`.
  6. De-energize (`OFF`) remains ALWAYS permitted for fail-safe isolation and honestly distinguishes GPIO OFF (`FEEDER_ACK_FEEDBACK_NOT_CONNECTED`) from contactor dry-contact verification (`FEEDER_ACK_CONTACTOR_CLOSED`).

Verified by `test_r3_2_2_production_lock` (`22/22 PASS`), `test_r1_heartbeat_and_actuators` (`22/22 PASS`), `test_task7_gpio_decoder_safety`, `test_task8_gpio_mcb_feedback`, and `test_r3_4_wire_e2e_pipeline` (`16/16 PASS`).
