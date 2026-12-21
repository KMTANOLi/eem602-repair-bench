// ============================================================================
//  SMART IoT PCB REPAIR BENCH  -  edge firmware for ESP32-S3-N16R8
//  EEM 602, University of Bahrain - Khuram Munawar
//
//  Sensors : MLX90640 32x24 thermal array (I2C bus A, 0x33), INA226 current (I2C bus B, 0x40)
//  Actuator: 5 V relay module, opto input, jumper on H (GPIO HIGH = DUT powered)
//
//  Protection on the bench (all run here, none needs the network):
//    Layer 1  INA226 ALERT -> interrupt opens relay (hardware over-current)
//             + software over-current check every sample
//    Layer 2  fast thermal rise, current step, hard delta-T ceiling
//    Layer 3  Isolation Forest anomaly (runs in bench_worker.py, sends TRIP)
//    Layer 4  time-to-limit warning, auto cut if not acknowledged in time
//    Layer 0  remote STOP, or press the start button during a run
//
//  MQTT topics (TOPIC_BASE + ...):
//    /telemetry  1 Hz during a run, every 2.5 s when idle
//    /frames     32x24 delta-T matrix: every 5 s in a run, preview when idle
//    /alerts     warnings, trips, acks
//    /run_end    outcome of each run
//    /status     online/offline (retained, last will)
//    /config     settings in   (retained; also accepts actions for old dashboards)
//    /cmd        actions in    START / STOP / ACK / TRIP  (never retained)
//
//  Board settings in Arduino IDE: "ESP32S3 Dev Module", Flash 16MB,
//  PSRAM "OPI PSRAM", Partition "16M Flash (3MB APP/9.9MB FATFS)".
// ============================================================================
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <Wire.h>
#include <PubSubClient.h>
#include <ArduinoJson.h>
#include <Adafruit_MLX90640.h>
#include <INA226_WE.h>
#include <algorithm>
#include <math.h>
#include "soc/gpio_reg.h"
#include <time.h>
#include "config.h"

#define FW_VERSION "1.0-s3"

// ---------------------------------------------------------------- topics
const String T_TELE   = String(TOPIC_BASE) + "/telemetry";
const String T_FRAMES = String(TOPIC_BASE) + "/frames";
const String T_ALERTS = String(TOPIC_BASE) + "/alerts";
const String T_END    = String(TOPIC_BASE) + "/run_end";
const String T_STATUS = String(TOPIC_BASE) + "/status";
const String T_CONFIG = String(TOPIC_BASE) + "/config";
const String T_CMD    = String(TOPIC_BASE) + "/cmd";

// ---------------------------------------------------------------- objects
Adafruit_MLX90640 mlx;
INA226_WE ina(&Wire1, INA_ADDR);   // own bus: camera reads never delay current reads
WiFiClient net;
PubSubClient mqtt(net);

// ---------------------------------------------------------------- settings
String boardId   = DEF_BOARD_ID;
String unitId    = "";
String runMode   = "healthy";       // "healthy" = golden enrolment run, anything else = test run
float  safeDtC   = DEF_SAFE_DT_C;
float  ocLimitMa = DEF_OC_MA;
float  tauS      = DEF_TAU_S;
float  dtdtFast  = DEF_DTDT_FAST;
float  warnLeadS = DEF_WARN_LEAD_S;
int    durationS = DEF_DURATION_S;

// ---------------------------------------------------------------- state
enum BenchState { IDLE, RUNNING, TRIPPED };
BenchState state = IDLE;
bool   mlxOk = false, inaOk = false;
volatile bool hwTrip = false;
volatile bool btnFlag = false;
volatile uint32_t btnMs = 0;

String runId = "";
String bootTag;
int    runCounter = 0;
uint32_t runStartMs = 0;
int    sampleK = 0;                 // seconds since run start (1 sample per second)
bool   warning = false, acked = false;
uint32_t warnSinceMs = 0;
int    fastCount = 0, hotCount = 0, frameErr = 0;
float  prevMa = -1;
String lastTrigger = "";
String lastCfgTrigger = "";
bool   ntpStarted = false;
String lastCause = "";
uint32_t lastIdleTick = 0, lastMqttTry = 0, lastEndMs = 0, lastStatusMs = 0;

// sensor data of the latest sample
float frame[768], scratch[768];
float ambientC = 0, maxDt = 0, currentMa = 0, busV = 0;
int   hotRow = 0, hotCol = 0;
const int HIST = 8;
float smoothHist[HIST];             // smoothed delta-T of the last samples
float rawHist[3];
int   histN = 0;

// ---------------------------------------------------------------- push alerts
struct PushMsg { char title[64]; char body[256]; char tags[40]; uint8_t prio; };
QueueHandle_t pushQ = nullptr;
bool onlinePushed = false;

// ---------------------------------------------------------------- prototypes
void pushTask(void* arg);
void pushNotify(const char* title, const String& body, const char* tags, uint8_t prio);
String boardLabel();
void relay(bool on);
void led(uint8_t r, uint8_t g, uint8_t b);
void showStateLed();
void updateStatusLeds();
void setupSensors();
void armInaAlert();
void netLoop();
void onMqtt(char* topic, byte* payload, unsigned int len);
void applySettings(JsonDocument& d);
void handleAction(const String& act, JsonDocument& d);
bool authOK(JsonDocument& d, String& lastSeen, const char* what);
void sha256hex(const uint8_t* data, size_t len, char* out);
bool startRun(const char* source);
void finishRun(const char* outcome, int layer, const String& cause);
void tripNow(int layer, const String& cause);
bool readSensors();
void runSample();
void idleTick();
float timeToLimit(float dt, float slope);
void publishTelemetry(float slope, float ttl);
void publishFrame(const char* mode, const String& id, int tS);
void publishAlert(const char* type, const String& cause, int layer);
void publishStatus(bool online);

// ============================================================================
void IRAM_ATTR onInaAlert() {
  // Layer 1: open the relay straight from the interrupt (register write, no library call)
  REG_WRITE(GPIO_OUT_W1TC_REG, 1UL << PIN_RELAY);
  hwTrip = true;
}

void IRAM_ATTR onButton() {
  uint32_t now = millis();
  if (now - btnMs > 250) { btnFlag = true; btnMs = now; }
}

void relay(bool on) { digitalWrite(PIN_RELAY, on ? HIGH : LOW); }

void led(uint8_t r, uint8_t g, uint8_t b) { rgbLedWrite(RGB_BUILTIN, r, g, b); }

// Green / red status LEDs on the bench (non-blocking, called every loop)
//   green steady   = idle, connected, all good      green slow blink = idle, no cloud connection
//   green 1 Hz     = test run in progress           red 1 Hz blink   = overheating warning, ACK needed
//   red steady     = TRIPPED, power cut (until the next START)
void updateStatusLeds() {
  uint32_t ms = millis();
  bool fast = (ms / 500) % 2, slow = (ms / 1000) % 2;   // camera reads block ~0.5 s, so keep blinks slow and even
  bool g = false, r = false;
  if (state == TRIPPED)                 r = true;
  else if (state == RUNNING && warning) r = fast;
  else if (state == RUNNING)            g = fast;
  else if (mqtt.connected())            g = true;
  else                                  g = slow;
  digitalWrite(PIN_LED_GREEN, g ? HIGH : LOW);
  digitalWrite(PIN_LED_RED, r ? HIGH : LOW);
}

void showStateLed() {
  if (state == RUNNING) { if (warning) led(25, 15, 0); else led(0, 25, 0); }
  else if (state == TRIPPED) led(30, 0, 0);
  else if (!mqtt.connected()) led(10, 10, 10);
  else led(0, 0, 20);
}

// ============================================================================
void setup() {
  pinMode(PIN_RELAY, OUTPUT);
  relay(false);                                     // safe state before anything else
  pinMode(PIN_START_BTN, INPUT_PULLUP);
  pinMode(PIN_LED_GREEN, OUTPUT);
  pinMode(PIN_LED_RED, OUTPUT);
  digitalWrite(PIN_LED_GREEN, LOW);
  digitalWrite(PIN_LED_RED, LOW);
  pinMode(PIN_INA_ALERT, INPUT_PULLUP);             // plus external 10k to 3V3
  Serial.begin(115200);
  uint32_t tw = millis();
  while (!Serial && millis() - tw < 3000) delay(10);     // native USB: give the Serial Monitor time to attach
  delay(200);
  Serial.println("\n=== Smart IoT PCB Repair Bench  fw " FW_VERSION " ===");

  char tag[6];
  snprintf(tag, sizeof tag, "%04x", (unsigned)(esp_random() & 0xFFFF));
  bootTag = tag;

  setupSensors();
  attachInterrupt(digitalPinToInterrupt(PIN_INA_ALERT), onInaAlert, FALLING);
  attachInterrupt(digitalPinToInterrupt(PIN_START_BTN), onButton, FALLING);

  pushQ = xQueueCreate(6, sizeof(PushMsg));
  xTaskCreatePinnedToCore(pushTask, "push", 12288, nullptr, 1, nullptr, 0);   // sends in the background

  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_PASS);                 // non-blocking: protection never waits for WiFi
  mqtt.setServer(MQTT_HOST, MQTT_PORT);
  mqtt.setBufferSize(7000);                         // 768-pixel frame is about 4.2 kB
  mqtt.setKeepAlive(30);
  mqtt.setSocketTimeout(10);                        // phone hotspots can take several seconds to answer
  mqtt.setCallback(onMqtt);
  showStateLed();
  Serial.printf("Pins: MLX SDA %d SCL %d | INA SDA %d SCL %d | RELAY %d ALERT %d BUTTON %d | broker %s:%d\n",
                PIN_SDA, PIN_SCL, PIN_INA_SDA, PIN_INA_SCL, PIN_RELAY, PIN_INA_ALERT, PIN_START_BTN, MQTT_HOST, MQTT_PORT);
}

void setupSensors() {
  Wire.begin(PIN_SDA, PIN_SCL);
  Wire.setClock(400000);
  mlxOk = mlx.begin(MLX90640_I2CADDR_DEFAULT, &Wire);
  if (mlxOk) {
    mlx.setMode(MLX90640_CHESS);
    mlx.setResolution(MLX90640_ADC_18BIT);
    mlx.setRefreshRate(MLX90640_4_HZ);
  }
  Wire1.begin(PIN_INA_SDA, PIN_INA_SCL, 400000);
  inaOk = ina.init();
  if (inaOk) {
    ina.setResistorRange(SHUNT_OHM, SHUNT_RANGE_A);
    ina.setAverage(INA226_AVERAGE_4);
    ina.setConversionTime(INA226_CONV_TIME_1100);    // ~9 ms per averaged reading
    ina.setMeasureMode(INA226_CONTINUOUS);
    ina.enableAlertLatch();
    armInaAlert();                                    // Layer 1 armed from boot, no network needed
  }
  Serial.printf("MLX90640: %s   INA226: %s\n", mlxOk ? "OK" : "NOT FOUND", inaOk ? "OK" : "NOT FOUND");
}

void armInaAlert() {
  if (!inaOk) return;
  ina.setAlertType(INA226_CURRENT_OVER, ocLimitMa);
  ina.readAndClearFlags();
}

// ============================================================================
void loop() {
  netLoop();
  updateStatusLeds();

  // heartbeat on the Serial Monitor every 10 s when idle, so you can always see the state
  static uint32_t lastBeat = 0;
  if (state != RUNNING && millis() - lastBeat > 10000) {
    lastBeat = millis();
    Serial.printf("[status] WiFi %s%s | MQTT %s | camera %s | INA226 %s | bus %.2f V, %.0f mA | state %s\n",
                  WiFi.status() == WL_CONNECTED ? "OK " : "NOT connected to " ,
                  WiFi.status() == WL_CONNECTED ? WiFi.localIP().toString().c_str() : WIFI_SSID,
                  mqtt.connected() ? "connected" : "NOT connected",
                  mlxOk ? "OK" : "MISSING", inaOk ? "OK" : "MISSING", busV, currentMa,
                  state == TRIPPED ? "TRIPPED" : "IDLE");
  }

  // Layer 1 fired (relay already open from the interrupt)
  if (hwTrip) {
    hwTrip = false;
    if (state == RUNNING) {
      tripNow(1, "LAYER 1 HARDWARE OVER-CURRENT (INA226 ALERT): relay opened by interrupt, limit " +
                     String(ocLimitMa, 0) + " mA");
    }
  }

  // physical button: start when idle, local emergency stop when running
  // (2.5 s lock-out after a start or stop so contact bounce on release can't undo the press)
  if (btnFlag) {
    btnFlag = false;
    if (state == RUNNING) {
      if (millis() - runStartMs > 2500) tripNow(0, "LAYER 0 LOCAL STOP: start button pressed during run");
    } else if (millis() - lastEndMs > 2500) {
      startRun("button");
    }
  }

  if (state == RUNNING) {
    uint32_t due = runStartMs + (uint32_t)(sampleK + 1) * 1000UL;
    if ((int32_t)(millis() - due) >= 0) runSample();
  } else if (millis() - lastIdleTick >= IDLE_TICK_MS) {
    lastIdleTick = millis();
    idleTick();
  }
}

// ============================================================================
void netLoop() {
  if (WiFi.status() != WL_CONNECTED) { showStateLed(); return; }
  if (!ntpStarted) { configTime(0, 0, "pool.ntp.org", "time.google.com"); ntpStarted = true; }   // for command freshness
  if (!mqtt.connected()) {
    // reconnect attempts block briefly, so space them out more during a run
    uint32_t gap = (state == RUNNING) ? 15000 : 3000;
    if (millis() - lastMqttTry < gap) return;
    lastMqttTry = millis();
    String cid = "bench-s3-" + WiFi.macAddress();
    cid.replace(":", "");
    String will = "{\"online\":false}";
    uint32_t t0 = millis();
    bool ok = mqtt.connect(cid.c_str(), T_STATUS.c_str(), 1, true, will.c_str());
    Serial.printf("MQTT connect to %s:%d took %lu ms\n", MQTT_HOST, MQTT_PORT, (unsigned long)(millis() - t0));
    if (ok) {
      mqtt.subscribe(T_CONFIG.c_str());
      mqtt.subscribe(T_CMD.c_str());
      publishStatus(true);
      Serial.printf("MQTT connected (IP %s)\n", WiFi.localIP().toString().c_str());
      if (!onlinePushed) {
        onlinePushed = true;
        pushNotify("Bench online", String("Repair bench connected, protection armed. Camera ") + (mlxOk ? "OK" : "MISSING") +
                   ", current sensor " + (inaOk ? "OK" : "MISSING") + ".", "electric_plug", 2);
      }
    } else {
      Serial.printf("MQTT connect failed, rc=%d (-4 = no answer in time, -2 = network unreachable)\n", mqtt.state());
    }
    showStateLed();
    return;
  }
  mqtt.loop();
  if (millis() - lastStatusMs > 30000) {        // re-assert "online" (a stale last-will can overwrite it)
    lastStatusMs = millis();
    publishStatus(true);
  }
}

void onMqtt(char* topic, byte* payload, unsigned int len) {
  JsonDocument d;
  if (deserializeJson(d, payload, len)) return;
  if (String(d["source"] | "") == "edge") return;          // ignore our own messages
  String act = d["action"] | "";
  // STOP and TRIP only ever cut power, so they are always accepted
  if (act == "STOP" || act == "TRIP") {
    String trig = d["trigger_id"] | "";
    if (trig.length() && trig == lastTrigger) return;
    lastTrigger = trig;
    handleAction(act, d);
    return;
  }
  if (act.length()) {                                        // START / ACK need the access code
    if (!authOK(d, lastTrigger, act.c_str())) return;
    handleAction(act, d);
  } else if (!d["board_id"].isNull() || !d["safe_delta_t_limit"].isNull()) {
    if (!authOK(d, lastCfgTrigger, "settings")) return;     // settings need the access code too
    applySettings(d);
  }
}

void applySettings(JsonDocument& d) {
  if (state == RUNNING) return;                              // never change limits mid-run
  bool changed = false;
  if (!d["board_id"].isNull())             { boardId   = d["board_id"].as<String>(); changed = true; }
  if (!d["unit_id"].isNull())              { unitId    = d["unit_id"].as<String>(); }
  if (!d["run_mode"].isNull())             { runMode   = d["run_mode"].as<String>(); changed = true; }
  if (!d["safe_delta_t_limit"].isNull())   { safeDtC   = constrain(d["safe_delta_t_limit"].as<float>(), 5.0f, LIMIT_MAX_DT_C); changed = true; }
  if (!d["overcurrent_limit_ma"].isNull()) { ocLimitMa = constrain(d["overcurrent_limit_ma"].as<float>(), 20.0f, I_HARD_MAX_MA); armInaAlert(); changed = true; }
  if (!d["tau_s"].isNull())                { tauS      = constrain(d["tau_s"].as<float>(), 5.0f, 600.0f); changed = true; }
  if (!d["dtdt_fast"].isNull())            { dtdtFast  = constrain(d["dtdt_fast"].as<float>(), 0.2f, 10.0f); changed = true; }
  if (!d["warn_lead_s"].isNull())          { warnLeadS = constrain(d["warn_lead_s"].as<float>(), 5.0f, 300.0f); changed = true; }
  if (!d["duration_s"].isNull())           { durationS = constrain(d["duration_s"].as<int>(), 20, 600); changed = true; }
  if (changed) {
    Serial.printf("Settings: board %s mode %s | limit +%.1f C | OC %.0f mA | tau %.0f s | fast %.2f C/s | lead %.0f s | %d s\n",
                  boardId.c_str(), runMode.c_str(), safeDtC, ocLimitMa, tauS, dtdtFast, warnLeadS, durationS);
  }
}

void handleAction(const String& act, JsonDocument& d) {
  if (act == "START") {
    if (!ALLOW_REMOTE_START) { publishAlert("info", "Remote START disabled: press the bench button", 0); return; }
    startRun("dashboard");
  } else if (act == "STOP") {
    if (state == RUNNING) tripNow(0, "LAYER 0 REMOTE CUTOFF: emergency stop from dashboard");
    else relay(false);
  } else if (act == "ACK") {
    if (state == RUNNING && warning && !acked) {
      acked = true;
      publishAlert("ack", "Technician ACKNOWLEDGED the warning at t=" + String(sampleK) + " s", 4);
    }
  } else if (act == "TRIP") {                                // Layer 3 from the worker
    String rid = d["run_id"] | "";
    if (state == RUNNING && (rid.length() == 0 || rid == runId)) {
      String cause = d["cause"] | "LAYER 3 ANOMALY TRIP";
      tripNow(d["layer"] | 3, cause);
    }
  }
}

// ============================================================================
bool startRun(const char* source) {
  if (state == RUNNING) return false;
  if (!mlxOk || !inaOk) {
    publishAlert("info", String("Cannot start: ") + (!mlxOk ? "thermal camera " : "") + (!inaOk ? "INA226 " : "") + "not detected", 0);
    return false;
  }
  ina.readAndClearFlags();
  delay(20);
  if (digitalRead(PIN_INA_ALERT) == LOW) {
    publishAlert("info", "Cannot start: INA226 ALERT line is held LOW (check 10k pull-up / wiring)", 1);
    return false;
  }
  runCounter++;
  char id[64];
  snprintf(id, sizeof id, "%s-%s-%02d", boardId.c_str(), bootTag.c_str(), runCounter);
  runId = id;
  warning = false; acked = false; warnSinceMs = 0;
  fastCount = 0; hotCount = 0; frameErr = 0; prevMa = -1; histN = 0;
  sampleK = 0;
  lastCause = "";
  hwTrip = false;
  state = RUNNING;
  runStartMs = millis();
  relay(true);                                               // energise the board under test
  showStateLed();
  publishAlert("start", "Run " + runId + " started (" + runMode + ", " + String(durationS) + " s) from " + source, 0);
  Serial.printf("\n>>> RUN %s started (%s)\n", runId.c_str(), runMode.c_str());
  return true;
}

void tripNow(int layer, const String& cause) {
  relay(false);
  if (state != RUNNING) return;
  Serial.printf(">>> TRIP layer %d at t=%d s: %s\n", layer, sampleK, cause.c_str());
  publishAlert("trip", cause, layer);
  pushNotify("TRIP - power cut", boardLabel() + "\n" + cause + "\nAt t=" + String(sampleK) + " s: hotspot +" +
             String(maxDt, 1) + " C, " + String(currentMa, 0) + " mA. Board is now unpowered.", "rotating_light", 5);
  if (mlxOk) publishFrame(runMode.c_str(), runId, sampleK);  // last thermal picture at the trip
  finishRun("tripped", layer, cause);
}

void finishRun(const char* outcome, int layer, const String& cause) {
  relay(false);
  state = (strcmp(outcome, "tripped") == 0) ? TRIPPED : IDLE;
  lastEndMs = millis();
  JsonDocument d;
  d["board_id"] = boardId;
  d["run_id"]   = runId;
  d["run_mode"] = runMode;
  d["outcome"]  = outcome;
  d["t_end_s"]  = sampleK;
  d["layer"]    = layer;
  d["cause"]    = cause;
  d["source"]   = "edge";
  char buf[512];
  size_t n = serializeJson(d, buf, sizeof buf);
  if (mqtt.connected()) mqtt.publish(T_END.c_str(), (uint8_t*)buf, n, false);
  Serial.printf(">>> RUN %s %s at t=%d s\n", runId.c_str(), outcome, sampleK);
  if (NTFY_RUN_DONE && strcmp(outcome, "completed") == 0) {
    pushNotify("Run completed - no faults", boardLabel() + "\n" + runMode + " run finished after " + String(sampleK) +
               " s. Max hotspot +" + String(maxDt, 1) + " C.", "white_check_mark", 2);
  }
  showStateLed();
}

// ============================================================================
bool readSensors() {
  if (mlx.getFrame(frame) != 0) return false;               // blocks ~0.5 s at 4 Hz
  // sanity filter: a corrupted I2C frame can report impossible temperatures (e.g. +700 C)
  for (int i = 0; i < 768; i++) {
    if (isnan(frame[i]) || frame[i] < -40.0f || frame[i] > 300.0f) return false;  // drop whole frame
  }
  // single dead/glitch pixel: much hotter than all 4 neighbours -> replace with neighbour mean
  for (int i = 0; i < 768; i++) {
    int r = i / 32, c = i % 32; float nMax = -1000, nSum = 0; int nN = 0;
    if (r > 0)  { float v = frame[i - 32]; nMax = max(nMax, v); nSum += v; nN++; }
    if (r < 23) { float v = frame[i + 32]; nMax = max(nMax, v); nSum += v; nN++; }
    if (c > 0)  { float v = frame[i - 1];  nMax = max(nMax, v); nSum += v; nN++; }
    if (c < 31) { float v = frame[i + 1];  nMax = max(nMax, v); nSum += v; nN++; }
    if (frame[i] - nMax > 20.0f) frame[i] = nSum / nN;
  }
  currentMa = ina.getCurrent_mA();
  busV      = ina.getBusVoltage_V();
  int hot = 0;
  float hi = -1000;
  for (int i = 0; i < 768; i++) if (frame[i] > hi) { hi = frame[i]; hot = i; }
  memcpy(scratch, frame, sizeof(frame));
  std::nth_element(scratch, scratch + 76, scratch + 768);   // 10th percentile = local ambient
  ambientC = scratch[76];
  maxDt    = max(0.0f, hi - ambientC);
  hotRow   = hot / 32;
  hotCol   = hot % 32;
  return true;
}

float timeToLimit(float dt, float slope) {
  // first-order RC heating: dT/dt = (Tss - T)/tau  ->  Tss = T + tau*slope
  if (dt >= safeDtC) return 0.0f;
  if (slope <= 0.03f) return -1.0f;
  float tFinal = dt + tauS * slope;
  if (tFinal <= safeDtC) return -1.0f;                      // will settle below the limit
  return -tauS * logf((tFinal - safeDtC) / (tFinal - dt));
}

void runSample() {
  sampleK++;
  if (!readSensors()) {
    if (++frameErr >= 3) tripNow(2, "SAFETY TRIP: thermal camera stopped responding during the run");
    return;
  }
  frameErr = 0;

  // smoothing: mean of the last 3 raw values, slope over the last 3 seconds
  rawHist[histN % 3] = maxDt;
  int nRaw = min(histN + 1, 3);
  float smooth = 0;
  for (int i = 0; i < nRaw; i++) smooth += rawHist[i];
  smooth /= nRaw;
  smoothHist[histN % HIST] = smooth;
  float slope = 0;
  if (histN >= 3) slope = (smooth - smoothHist[(histN - 3) % HIST]) / 3.0f;
  histN++;
  float ttl = timeToLimit(smooth, slope);
  bool pastMask = sampleK > STARTUP_MASK_S;

  // ---- Layer 1 (software backup of the hardware alert)
  if (currentMa > ocLimitMa) {
    tripNow(1, "LAYER 1 SOFTWARE OVER-CURRENT: " + String(currentMa, 0) + " mA > " + String(ocLimitMa, 0) + " mA");
    return;
  }
  // ---- Layer 2
  if (pastMask && prevMa >= 0 && (currentMa - prevMa) > DI_JUMP_MA) {
    tripNow(2, "LAYER 2 CURRENT SURGE TRIP: +" + String(currentMa - prevMa, 0) + " mA in one second");
    return;
  }
  prevMa = currentMa;
  fastCount = (pastMask && slope > dtdtFast) ? fastCount + 1 : 0;
  if (fastCount >= 2) {
    tripNow(2, "LAYER 2 FAST SURGE TRIP: rapid rise " + String(slope, 2) + " C/s (limit " + String(dtdtFast, 2) + ")");
    return;
  }
  hotCount = (maxDt >= safeDtC) ? hotCount + 1 : 0;
  if (hotCount >= 2) {
    tripNow(2, "LAYER 2 HARD THERMAL LIMIT: delta-T +" + String(maxDt, 1) + " C reached limit +" + String(safeDtC, 1) + " C");
    return;
  }
  // ---- Layer 4
  if (pastMask && ttl >= 0 && ttl <= warnLeadS) {
    if (!warning) {
      warning = true;
      warnSinceMs = millis();
      publishAlert("warning", "LAYER 4 WARNING: limit +" + String(safeDtC, 0) + " C predicted in " + String(ttl, 0) +
                              " s. Press ACK within " + String(ACK_TIMEOUT_S) + " s", 4);
      pushNotify("WARNING - overheating predicted", boardLabel() + "\nLimit +" + String(safeDtC, 0) + " C expected in about " +
                 String(ttl, 0) + " s (now +" + String(maxDt, 1) + " C). Press ACK on the dashboard within " +
                 String(ACK_TIMEOUT_S) + " s or power will be cut.", "warning", 4);
      showStateLed();
    } else if (!acked && millis() - warnSinceMs >= ACK_TIMEOUT_S * 1000UL) {
      tripNow(4, "LAYER 4 UNACKNOWLEDGED TIMEOUT: no response " + String(ACK_TIMEOUT_S) + " s after the warning");
      return;
    }
  }

  publishTelemetry(slope, ttl);
  if (sampleK % FRAME_EVERY_S == 0) publishFrame(runMode.c_str(), runId, sampleK);
  Serial.printf("t=%3d  dT %5.1f C  slope %+5.2f  I %6.1f mA  V %5.2f  TTL %6.1f  hot(%d,%d)%s\n",
                sampleK, maxDt, slope, currentMa, busV, ttl, hotRow, hotCol, warning ? "  WARNING" : "");

  if (sampleK >= durationS) finishRun("completed", 0, "Run completed with no trips");
}

void idleTick() {
  if (!mlxOk) { showStateLed(); return; }
  if (!readSensors()) return;
  if (mqtt.connected()) {
    publishTelemetry(0, -1);
    publishFrame("preview", "preview", 0);                  // live picture for aiming the camera
  }
  showStateLed();
}

// ============================================================================
void publishTelemetry(float slope, float ttl) {
  if (!mqtt.connected()) return;
  JsonDocument d;
  bool running = (state == RUNNING);
  d["board_id"]      = boardId;
  d["run_id"]        = running ? runId : String("idle");
  d["run_mode"]      = running ? runMode : String("idle");
  d["t_s"]           = running ? sampleK : 0;
  d["ambient_c"]     = roundf(ambientC * 10) / 10.0;
  d["max_delta_t_c"] = roundf(maxDt * 10) / 10.0;
  d["dT_dt"]         = roundf(slope * 100) / 100.0;
  d["current_ma"]    = roundf(currentMa * 10) / 10.0;
  d["bus_v"]         = roundf(busV * 100) / 100.0;
  if (ttl >= 0) d["time_to_limit_s"] = roundf(ttl * 10) / 10.0;
  else          d["time_to_limit_s"] = nullptr;
  d["hot_row"]       = hotRow;
  d["hot_col"]       = hotCol;
  d["safe_delta_t_limit"] = safeDtC;
  d["switch"]        = running ? "ON" : "OFF";
  d["state"]         = running ? (warning ? (acked ? "WARNING-ACK" : "WARNING") : "RUNNING")
                               : (state == TRIPPED ? "TRIPPED" : "IDLE");
  char buf[640];
  size_t n = serializeJson(d, buf, sizeof buf);
  mqtt.publish(T_TELE.c_str(), (uint8_t*)buf, n, false);
}

void publishFrame(const char* mode, const String& id, int tS) {
  if (!mqtt.connected()) return;
  static char buf[6500];
  int n = snprintf(buf, sizeof buf,
                   "{\"board_id\":\"%s\",\"run_id\":\"%s\",\"run_mode\":\"%s\",\"t_s\":%d,\"ambient_c\":%.1f,\"delta_t_matrix\":[",
                   boardId.c_str(), id.c_str(), mode, tS, ambientC);
  for (int r = 0; r < 24; r++) {
    buf[n++] = '[';
    for (int c = 0; c < 32; c++) {
      float v = max(0.0f, frame[r * 32 + c] - ambientC);
      n += snprintf(buf + n, sizeof(buf) - n, "%.1f%s", v, c < 31 ? "," : "");
    }
    n += snprintf(buf + n, sizeof(buf) - n, "]%s", r < 23 ? "," : "]}");
  }
  mqtt.publish(T_FRAMES.c_str(), (uint8_t*)buf, n, false);
}

void publishAlert(const char* type, const String& cause, int layer) {
  Serial.printf("[%s] %s\n", type, cause.c_str());
  if (!mqtt.connected()) return;
  JsonDocument d;
  d["board_id"] = boardId;
  d["run_id"]   = runId;
  d["type"]     = type;
  d["layer"]    = layer;
  d["t_s"]      = sampleK;
  d["cause"]    = cause;
  d["source"]   = "edge";
  char buf[512];
  size_t n = serializeJson(d, buf, sizeof buf);
  mqtt.publish(T_ALERTS.c_str(), (uint8_t*)buf, n, false);
}

void publishStatus(bool online) {
  JsonDocument d;
  d["online"]   = online;
  d["fw"]       = FW_VERSION;
  d["ip"]       = WiFi.localIP().toString();
  d["mlx_ok"]   = mlxOk;
  d["ina_ok"]   = inaOk;
  d["board_id"] = boardId;
  char buf[256];
  size_t n = serializeJson(d, buf, sizeof buf);
  mqtt.publish(T_STATUS.c_str(), (uint8_t*)buf, n, true);
}

// ============================================================================
//  Phone alerts through ntfy.sh. Runs on core 0 so an HTTPS request (1-2 s)
//  never delays the protection loop on core 1. Alerts wait (up to 2 min) for
//  WiFi if it is down, so a trip during a WiFi drop is still reported.
// ============================================================================
String boardLabel() {
  String s = "Board " + boardId;
  if (unitId.length()) s += " / unit " + unitId;
  return s;
}

void pushNotify(const char* title, const String& body, const char* tags, uint8_t prio) {
  if (!NTFY_ENABLED || pushQ == nullptr) return;
  PushMsg m;
  strlcpy(m.title, title, sizeof m.title);
  strlcpy(m.body, body.c_str(), sizeof m.body);
  strlcpy(m.tags, tags, sizeof m.tags);
  m.prio = prio;
  xQueueSend(pushQ, &m, 0);                                  // never blocks the caller
}

void pushTask(void* arg) {
  PushMsg m;
  for (;;) {
    if (xQueueReceive(pushQ, &m, portMAX_DELAY) != pdTRUE) continue;
    for (int wait = 0; WiFi.status() != WL_CONNECTED && wait < 120; wait++) vTaskDelay(pdMS_TO_TICKS(1000));
    for (int attempt = 0; attempt < 3; attempt++) {
      if (WiFi.status() != WL_CONNECTED) break;
      WiFiClientSecure tls;
      tls.setInsecure();                                     // public notification, no secrets in it
      HTTPClient http;
      http.setTimeout(6000);
      if (!http.begin(tls, String("https://ntfy.sh/") + NTFY_TOPIC)) break;
      http.addHeader("Title", m.title);
      http.addHeader("Priority", String(m.prio));
      http.addHeader("Tags", m.tags);
      if (strlen(NTFY_CLICK_URL)) http.addHeader("Click", NTFY_CLICK_URL);
      int code = http.POST((uint8_t*)m.body, strlen(m.body));
      http.end();
      Serial.printf("[push] \"%s\" -> HTTP %d\n", m.title, code);
      if (code == 200) break;
      vTaskDelay(pdMS_TO_TICKS(3000));
    }
  }
}

// ============================================================================
//  Access code check. The dashboard never sends the code itself, only
//  sha256(code ":" trigger_id). trigger_id carries the dashboard's clock in
//  milliseconds, so a copied message is refused after 2 minutes (once the ESP32
//  has the time from NTP) and the same message is never accepted twice.
// ============================================================================
bool authOK(JsonDocument& d, String& lastSeen, const char* what) {
  String trig = d["trigger_id"] | "";
  String auth = d["auth"] | "";
  if (trig.length() < 2 || auth.length() != 64 || trig == lastSeen) {
    if (trig != lastSeen) publishAlert("info", String("Refused ") + what + ": missing access code", 0);
    return false;
  }
  String msg = String(ACCESS_CODE) + ":" + trig;
  char hex[65];
  sha256hex((const uint8_t*)msg.c_str(), msg.length(), hex);
  if (!auth.equalsIgnoreCase(hex)) {
    publishAlert("info", String("Refused ") + what + ": wrong access code", 0);
    return false;
  }
  time_t now = time(nullptr);
  if (now > 1700000000) {                                    // clock synced
    double sentS = atof(trig.c_str() + 1) / 1000.0;
    if (fabs((double)now - sentS) > 120) {
      publishAlert("info", String("Refused ") + what + ": command too old (check the PC clock)", 0);
      return false;
    }
  }
  lastSeen = trig;
  return true;
}

// Small self-contained SHA-256 (works on any ESP32 Arduino core version)
static const uint32_t K256[64] = {
  0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,0xd807aa98,0x12835b01,
  0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,
  0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,
  0x06ca6351,0x14292967,0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
  0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,0x19a4c116,0x1e376c08,
  0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,
  0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2};
#define ROR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))
static void sha256block(uint32_t* H, const uint8_t* p) {
  uint32_t w[64];
  for (int i = 0; i < 16; i++) w[i] = (uint32_t)p[4*i] << 24 | (uint32_t)p[4*i+1] << 16 | (uint32_t)p[4*i+2] << 8 | p[4*i+3];
  for (int i = 16; i < 64; i++) {
    uint32_t s0 = ROR(w[i-15], 7) ^ ROR(w[i-15], 18) ^ (w[i-15] >> 3);
    uint32_t s1 = ROR(w[i-2], 17) ^ ROR(w[i-2], 19) ^ (w[i-2] >> 10);
    w[i] = w[i-16] + s0 + w[i-7] + s1;
  }
  uint32_t a = H[0], b = H[1], c = H[2], d = H[3], e = H[4], f = H[5], g = H[6], h = H[7];
  for (int i = 0; i < 64; i++) {
    uint32_t t1 = h + (ROR(e, 6) ^ ROR(e, 11) ^ ROR(e, 25)) + ((e & f) ^ (~e & g)) + K256[i] + w[i];
    uint32_t t2 = (ROR(a, 2) ^ ROR(a, 13) ^ ROR(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
    h = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
  }
  H[0] += a; H[1] += b; H[2] += c; H[3] += d; H[4] += e; H[5] += f; H[6] += g; H[7] += h;
}
void sha256hex(const uint8_t* data, size_t len, char* out) {
  uint32_t H[8] = {0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19};
  uint8_t blk[64];
  size_t i = 0;
  for (; i + 64 <= len; i += 64) sha256block(H, data + i);
  size_t rem = len - i;
  memset(blk, 0, 64);
  memcpy(blk, data + i, rem);
  blk[rem] = 0x80;
  if (rem >= 56) { sha256block(H, blk); memset(blk, 0, 64); }
  uint64_t bits = (uint64_t)len * 8;
  for (int k = 0; k < 8; k++) blk[63 - k] = bits >> (8 * k);
  sha256block(H, blk);
  for (int k = 0; k < 8; k++) sprintf(out + 8 * k, "%08x", (unsigned)H[k]);
  out[64] = 0;
}
