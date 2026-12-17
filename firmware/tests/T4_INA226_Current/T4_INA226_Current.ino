// ============================================================================
// T4  INA226 CURRENT SENSOR TEST  -  ESP32-S3
// Wiring (logic): VCC -> 3V3, GND -> GND, SDA -> GPIO 15, SCL -> GPIO 16 (own I2C bus),
//                 ALE -> GPIO 5   (open-drain, pulled up to 3V3)
// Wiring (power): buck OUT+ -> IN+ ; IN- -> load ; load -> buck OUT- ;
//                 VBS -> IN-  (so bus voltage is the voltage on the load side)
// Module shunt is R100 = 0.1 ohm -> measures up to about 0.8 A.
// Library: "INA226_WE" by Wolfgang Ewald
// Serial Monitor: 115200 baud. Commands (type then Enter):
//   a150   set the hardware over-current alert to 150 mA (any number)
//   r      clear a latched alert
// ============================================================================
#include <Wire.h>
#include <INA226_WE.h>

#define PIN_SDA   15    // INA226 has its own I2C bus (Wire1)
#define PIN_SCL   16
#define PIN_ALERT 5

const float SHUNT_OHM   = 0.1;    // R100 on the module
const float RANGE_A     = 0.8;    // max current expected with this shunt

INA226_WE ina(&Wire1, 0x44);   // this module answers at 0x44 (found by T2)
float alertLimitMa = 150.0;

void armAlert(float mA);

void setup() {
  Serial.begin(115200);
  uint32_t tw = millis();
  while (!Serial && millis() - tw < 5000) delay(10);   // native USB: wait for Serial Monitor
  delay(300);
  Serial.println("\n==== T4 INA226 TEST ====");
  Wire1.begin(PIN_SDA, PIN_SCL, 400000);
  pinMode(PIN_ALERT, INPUT_PULLUP);   // module has no pull-up on ALE; add 10k to 3V3 for the real bench

  if (!ina.init()) {
    Serial.println("INA226 NOT found at 0x44. Run T2 first.");
    while (true) delay(1000);
  }
  ina.setResistorRange(SHUNT_OHM, RANGE_A);
  ina.setAverage(INA226_AVERAGE_4);
  ina.setConversionTime(INA226_CONV_TIME_1100);
  ina.setMeasureMode(INA226_CONTINUOUS);
  ina.enableAlertLatch();               // ALE stays LOW until cleared, like the real bench
  armAlert(alertLimitMa);
  Serial.println("Columns: bus V | shunt mV | current mA | power mW | ALE pin");
}

void loop() {
  if (Serial.available()) {
    String s = Serial.readStringUntil('\n');
    s.trim();
    if (s.startsWith("a")) armAlert(s.substring(1).toFloat());
    if (s == "r") { ina.readAndClearFlags(); Serial.println("Alert cleared."); }
  }

  float busV  = ina.getBusVoltage_V();
  float shunt = ina.getShuntVoltage_mV();
  float mA    = ina.getCurrent_mA();
  float mW    = ina.getBusPower();
  bool alert  = digitalRead(PIN_ALERT) == LOW;
  Serial.printf("%6.3f V | %7.3f mV | %7.1f mA | %7.1f mW | %s\n",
                busV, shunt, mA, mW, alert ? "ALERT (LOW) <- over-current tripped" : "ok (HIGH)");
  delay(500);
}

void armAlert(float mA) {
  if (mA < 10) mA = 10;
  alertLimitMa = mA;
  ina.setAlertType(INA226_CURRENT_OVER, alertLimitMa);
  ina.readAndClearFlags();
  Serial.printf("Hardware alert armed at %.0f mA (ALE goes LOW above this).\n", alertLimitMa);
}
