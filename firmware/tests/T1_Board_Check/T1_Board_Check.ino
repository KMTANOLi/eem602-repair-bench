// ============================================================================
// T1  BOARD CHECK  -  ESP32-S3-N16R8 (CH343P "COM" USB-C port)
// Checks: serial link, chip/flash/PSRAM, WiFi scan, WiFi join, and that the
// MQTT broker can be reached on TCP port 1883.
// Serial Monitor: 115200 baud.
// ============================================================================
#include <WiFi.h>
#include <esp_chip_info.h>

// ---- EDIT THESE THREE LINES ------------------------------------------------
const char* WIFI_SSID   = "YOUR_WIFI_NAME";      // 2.4 GHz only (ESP32 has no 5 GHz)
const char* WIFI_PASS   = "YOUR_WIFI_PASSWORD";
const char* MQTT_HOST   = "broker.hivemq.com";   // or your PC's IP, e.g. "192.168.43.20"
// ----------------------------------------------------------------------------
const uint16_t MQTT_PORT = 1883;

void printChip();
void scanWifi();
void joinWifi();
void checkBroker();
void ledColour(uint8_t r, uint8_t g, uint8_t b);

void setup() {
  Serial.begin(115200);
  uint32_t tw = millis();
  while (!Serial && millis() - tw < 5000) delay(10);   // native USB: wait for Serial Monitor
  delay(300);
  Serial.println();
  Serial.println("==== T1 BOARD CHECK ====");
  ledColour(0, 0, 20);
  printChip();
  scanWifi();
  joinWifi();
  checkBroker();
  Serial.println("\nT1 finished. Broker check repeats every 10 s.");
}

void loop() {
  static uint32_t last = 0;
  if (millis() - last > 10000) {
    last = millis();
    if (WiFi.status() != WL_CONNECTED) joinWifi();
    checkBroker();
  }
}

void printChip() {
  esp_chip_info_t info;
  esp_chip_info(&info);
  Serial.printf("Chip model     : %s  rev %d, %d cores\n", ESP.getChipModel(), info.revision, info.cores);
  Serial.printf("CPU frequency  : %lu MHz\n", (unsigned long)ESP.getCpuFreqMHz());
  Serial.printf("Flash size     : %lu MB   (expect 16)\n", (unsigned long)(ESP.getFlashChipSize() / (1024 * 1024)));
  Serial.printf("PSRAM size     : %lu MB   (expect 8; 0 means PSRAM option is off)\n", (unsigned long)(ESP.getPsramSize() / (1024 * 1024)));
  Serial.printf("Free heap      : %lu bytes\n", (unsigned long)ESP.getFreeHeap());
  Serial.printf("WiFi MAC       : %s\n", WiFi.macAddress().c_str());
}

void scanWifi() {
  Serial.println("\nScanning WiFi (2.4 GHz)...");
  WiFi.mode(WIFI_STA);
  WiFi.disconnect();
  delay(200);
  int n = WiFi.scanNetworks();
  if (n <= 0) { Serial.println("  No networks found. Check the antenna end of the board is clear."); return; }
  bool seen = false;
  for (int i = 0; i < n && i < 15; i++) {
    Serial.printf("  %2d  %-28s  RSSI %4d dBm  ch %2d\n", i + 1, WiFi.SSID(i).c_str(), WiFi.RSSI(i), WiFi.channel(i));
    if (WiFi.SSID(i) == WIFI_SSID) seen = true;
  }
  Serial.println(seen ? "  -> Your network is visible." : "  -> Your network is NOT in the list (5 GHz only? hotspot off?)");
  WiFi.scanDelete();
}

void joinWifi() {
  Serial.printf("\nJoining \"%s\" ", WIFI_SSID);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  uint32_t t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < 15000) { delay(400); Serial.print("."); }
  if (WiFi.status() == WL_CONNECTED) {
    Serial.printf("\n  CONNECTED  IP %s  RSSI %d dBm\n", WiFi.localIP().toString().c_str(), WiFi.RSSI());
    ledColour(0, 20, 0);
  } else {
    Serial.println("\n  FAILED. Check name/password. University WPA2-Enterprise networks will not work: use a phone hotspot.");
    ledColour(20, 0, 0);
  }
}

void checkBroker() {
  if (WiFi.status() != WL_CONNECTED) return;
  WiFiClient c;
  uint32_t t0 = millis();
  bool ok = c.connect(MQTT_HOST, MQTT_PORT, 4000);
  Serial.printf("Broker %s:%u  ->  %s (%lu ms)\n", MQTT_HOST, MQTT_PORT, ok ? "REACHABLE" : "NOT reachable",
                (unsigned long)(millis() - t0));
  c.stop();
}

void ledColour(uint8_t r, uint8_t g, uint8_t b) {
  // On-board RGB LED on GPIO 48. Some boards need the "RGB" solder pad bridged before it lights.
  rgbLedWrite(RGB_BUILTIN, r, g, b);
}
