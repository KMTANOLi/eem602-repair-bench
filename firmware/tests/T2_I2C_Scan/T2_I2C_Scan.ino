// ============================================================================
// T2  I2C SCAN  -  ESP32-S3, two separate I2C buses (no shared wires needed)
// Bus A (Wire) : MLX90640  SDA -> GPIO 8,  SCL -> GPIO 9,  VCC -> 3V3, GND -> GND
// Bus B (Wire1): INA226    SDA -> GPIO 15, SCL -> GPIO 16, VCC -> other 3V3 pin, GND -> another GND pin
// Expected: 0x33 on bus A (thermal camera), 0x40 on bus B (current sensor)
// Serial Monitor: 115200 baud. Scans every 5 s so you can plug parts in one by one.
// ============================================================================
#include <Wire.h>

#define PIN_SDA 8      // bus A: MLX90640
#define PIN_SCL 9
#define PIN_SDA2 15    // bus B: INA226
#define PIN_SCL2 16

const char* nameOf(uint8_t a);
int scanBus(TwoWire& w, const char* name, bool& mlx, bool& ina);

void setup() {
  Serial.begin(115200);
  uint32_t tw = millis();
  while (!Serial && millis() - tw < 5000) delay(10);   // native USB: wait for Serial Monitor
  delay(300);
  Serial.println("\n==== T2 I2C SCAN  bus A: SDA 8/SCL 9   bus B: SDA 15/SCL 16 ====");
  Wire.begin(PIN_SDA, PIN_SCL, 100000);
  Wire1.begin(PIN_SDA2, PIN_SCL2, 100000);
}

void loop() {
  bool mlxA = false, inaA = false, mlxB = false, inaB = false;
  Serial.println("\nScanning 0x08..0x77 on both buses ...");
  scanBus(Wire,  "A (GPIO 8/9)  ", mlxA, inaA);
  scanBus(Wire1, "B (GPIO 15/16)", mlxB, inaB);
  Serial.printf("  MLX90640 on bus A: %s   INA226 on bus B: %s\n", mlxA ? "OK" : "missing", inaB ? "OK" : "missing");
  if (mlxB || inaA) Serial.println("  Note: a sensor is on the other bus - swap its SDA/SCL wires to the pins listed above.");
  delay(5000);
}

int scanBus(TwoWire& w, const char* name, bool& mlx, bool& ina) {
  int found = 0;
  for (uint8_t a = 0x08; a <= 0x77; a++) {
    w.beginTransmission(a);
    if (w.endTransmission() == 0) {
      Serial.printf("  bus %s  found 0x%02X  %s\n", name, a, nameOf(a));
      found++;
      if (a == 0x33) mlx = true;
      if (a >= 0x40 && a <= 0x4F) ina = true;   // INA226 range 0x40-0x4F
    }
  }
  if (found == 0) Serial.printf("  bus %s  nothing found (check GND, SDA/SCL swapped, VCC on 3V3)\n", name);
  return found;
}

const char* nameOf(uint8_t a) {
  switch (a) {
    case 0x33: return "<- MLX90640 thermal camera";
    case 0x40: return "<- INA226 current sensor (A0=A1=GND)";
    case 0x41: case 0x44: case 0x45: return "<- INA226 with address jumpers changed";
    default:   return "";
  }
}
