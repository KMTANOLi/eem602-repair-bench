// ============================================================================
// T3  THERMAL CAMERA TEST  -  MLX90640 (32 x 24) on ESP32-S3
// Wiring: SDA -> GPIO 8, SCL -> GPIO 9, VCC -> 3V3, GND -> GND
// Library: "Adafruit MLX90640" (+ Adafruit BusIO, installed with it)
// Serial Monitor: 115200 baud.  Prints a text heat map + numbers every frame.
//   Type  f + Enter  -> dump one full frame as CSV (24 rows x 32 values)
//   Type  p + Enter  -> pause / resume the map
// What "good" looks like: ambient 20-30 C, a hand held 20 cm away makes a
// clear bright patch, the hottest pixel moves when you move your hand.
// ============================================================================
#include <Wire.h>
#include <Adafruit_MLX90640.h>
#include <algorithm>

#define PIN_SDA 8
#define PIN_SCL 9

Adafruit_MLX90640 mlx;
float frame[32 * 24];
float sorted_[32 * 24];
bool paused = false;

void printMap(float lo, float hi);
void dumpCsv();

void setup() {
  Serial.begin(115200);
  uint32_t tw = millis();
  while (!Serial && millis() - tw < 5000) delay(10);   // native USB: wait for Serial Monitor
  delay(300);
  Serial.println("\n==== T3 THERMAL CAMERA TEST ====");
  Wire.begin(PIN_SDA, PIN_SCL);
  Wire.setClock(400000);

  if (!mlx.begin(MLX90640_I2CADDR_DEFAULT, &Wire)) {
    Serial.println("MLX90640 NOT found at 0x33. Run T2 first; check 3V3, GND, SDA=8, SCL=9.");
    while (true) delay(1000);
  }
  Serial.printf("MLX90640 found. Serial number: %04X-%04X-%04X\n",
                mlx.serialNumber[0], mlx.serialNumber[1], mlx.serialNumber[2]);
  mlx.setMode(MLX90640_CHESS);
  mlx.setResolution(MLX90640_ADC_18BIT);
  mlx.setRefreshRate(MLX90640_4_HZ);
  Serial.println("Mode CHESS, 18-bit, 4 Hz. Row 0 is printed at the top.");
}

void loop() {
  while (Serial.available()) {
    char c = Serial.read();
    if (c == 'f') dumpCsv();
    if (c == 'p') paused = !paused;
  }

  uint32_t t0 = millis();
  int err = mlx.getFrame(frame);
  uint32_t readMs = millis() - t0;
  if (err != 0) {
    Serial.printf("getFrame error %d (loose wire or I2C too fast?)\n", err);
    delay(500);
    return;
  }

  // numbers
  int hotIdx = 0;
  float lo = 1e9, hi = -1e9, sum = 0;
  for (int i = 0; i < 768; i++) {
    float v = frame[i];
    sum += v;
    if (v < lo) lo = v;
    if (v > hi) { hi = v; hotIdx = i; }
  }
  memcpy(sorted_, frame, sizeof(frame));
  std::nth_element(sorted_, sorted_ + 76, sorted_ + 768);   // 10th percentile = ambient estimate
  float ambient = sorted_[76];
  float centre = frame[12 * 32 + 16];

  if (!paused) printMap(lo, hi);
  Serial.printf("ambient(10th pct) %.1f C | min %.1f | max %.1f at (row %d, col %d) | dT %.1f C | centre %.1f | mean %.1f | read %lu ms\n",
                ambient, lo, hi, hotIdx / 32, hotIdx % 32, hi - ambient, centre, sum / 768.0f, (unsigned long)readMs);

  if (hi > 300 || lo < -40) Serial.println("  !! Values out of range: this may be an MLX90641 (16x12), not an MLX90640.");
}

void printMap(float lo, float hi) {
  const char* ramp = " .:-=+*#%@";
  float span = max(hi - lo, 1.0f);
  Serial.println("+--------------------------------+");
  for (int r = 0; r < 24; r++) {
    Serial.print('|');
    for (int c = 0; c < 32; c++) {
      int k = (int)((frame[r * 32 + c] - lo) / span * 9.0f + 0.5f);
      Serial.print(ramp[constrain(k, 0, 9)]);
    }
    Serial.println('|');
  }
  Serial.println("+--------------------------------+");
}

void dumpCsv() {
  Serial.println("CSV_BEGIN");
  for (int r = 0; r < 24; r++) {
    for (int c = 0; c < 32; c++) {
      Serial.print(frame[r * 32 + c], 2);
      Serial.print(c < 31 ? ',' : '\n');
    }
  }
  Serial.println("CSV_END");
}
