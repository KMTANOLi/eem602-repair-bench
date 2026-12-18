// ============================================================================
//  config.h  -  everything you normally need to edit is in this file
// ============================================================================
#pragma once

// Private values (WiFi, topic, access code, alert topic) live in secrets.h,
// which is never uploaded to GitHub. Copy secrets_example.h to secrets.h and fill it in.
#include "secrets.h"

// ---------------- MQTT broker ------------------------------------------------
// Option A (no install): free public broker. Needs internet on the WiFi.
#define MQTT_HOST   "broker.hivemq.com"
// Option B (offline): Mosquitto on your laptop. Put the laptop's IP here,
// e.g. "192.168.43.20" (run ipconfig on the laptop to find it).
// #define MQTT_HOST   "192.168.43.20"
#define MQTT_PORT   1883

// TOPIC_BASE (in secrets.h) must match the dashboard and bench_worker.py.

// 1 = dashboard START button may energise the board.
// 0 = only the physical start button can energise it (remote can still STOP).
#define ALLOW_REMOTE_START 1

// ---------------- Phone push alerts (ntfy, free, no account) -------------------
// 1. Install the "ntfy" app (iPhone / Android).  2. Tap + and subscribe to the
// topic name below (exactly).  3. The bench sends trips/warnings straight from
// the ESP32 - the laptop does not need to be on.
// Anyone who knows the topic name can read it, so keep the random part.
#define NTFY_ENABLED    1
#define NTFY_RUN_DONE   1      // 1 = also a quiet note when a run completes without trips
#define NTFY_CLICK_URL  ""     // optional: dashboard link opened when you tap the alert

// ---------------- Pins (ESP32-S3-N16R8 dev board) ----------------------------
#define PIN_SDA        8     // I2C bus A (Wire)  -> MLX90640 SDA
#define PIN_SCL        9     // I2C bus A (Wire)  -> MLX90640 SCL
#define PIN_INA_SDA    15    // I2C bus B (Wire1) -> INA226 SDA
#define PIN_INA_SCL    16    // I2C bus B (Wire1) -> INA226 SCL
#define INA_ADDR       0x44  // address T2 found for this INA226 module
#define PIN_RELAY      4     // relay module IN (jumper on H = high-level trigger)
#define PIN_INA_ALERT  5     // INA226 ALE (add 10k pull-up to 3V3)
#define PIN_START_BTN  6     // push button to GND. Press while running = local stop
#define PIN_LED_GREEN  17    // green LED + 200-220 ohm to GND: all good
#define PIN_LED_RED    18    // red LED + 200-220 ohm to GND: warning (blinks) / tripped (steady)

// ---------------- INA226 module ----------------------------------------------
#define SHUNT_OHM      0.1f  // R100 resistor on the module
#define SHUNT_RANGE_A  0.8f  // INA226 full scale is 81.92 mV -> 0.82 A with 0.1 ohm

// ---------------- Hard ceilings (MQTT can never raise these) ------------------
#define LIMIT_MAX_DT_C 85.0f   // max allowed hotspot rise above ambient
#define I_HARD_MAX_MA  750.0f  // max allowed current with the 0.1 ohm shunt

// ---------------- Defaults until the dashboard sends a profile ---------------
#define DEF_BOARD_ID     "RES-LOAD-01"
#define DEF_SAFE_DT_C    40.0f   // Layer 2 hard limit / TTL target (C above ambient)
#define DEF_OC_MA        350.0f  // Layer 1 over-current (hardware alert + software)
#define DEF_TAU_S        40.0f   // thermal time constant used by the TTL model
#define DEF_DTDT_FAST    1.5f    // Layer 2 fast-rise trip (C per second)
#define DEF_WARN_LEAD_S  45.0f   // Layer 4 warns when TTL drops below this
#define DEF_DURATION_S   120     // length of one test run (s)

// ---------------- Timing -----------------------------------------------------
#define STARTUP_MASK_S   5     // ignore slope / current-jump trips for the first seconds
#define ACK_TIMEOUT_S    12    // Layer 4: cut power if a warning is not acknowledged
#define DI_JUMP_MA       200.0f// Layer 2: current step between two samples that trips
#define FRAME_EVERY_S    5     // thermal frame to the worker during a run
#define IDLE_TICK_MS     2500  // idle: live preview frame + readings for aiming the camera
