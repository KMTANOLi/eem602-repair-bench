// ============================================================================
// T5  RELAY + START BUTTON TEST  -  ESP32-S3
// Relay module (SRD-05VDC-SL-C, opto input, H/L jumper):
//   jumper on H (high-level trigger)
//   DC+ -> 5V,  DC- -> GND,  IN -> GPIO 4
//   Contacts: COM and NO are the switch; NC is not used.
// Start button: one leg -> GPIO 6, other leg -> GND (internal pull-up used)
// Serial Monitor: 115200 baud. Commands:  1 = ON   0 = OFF   t = click test x5
// Test with NO load on the contacts first; then a multimeter on COM-NO (continuity).
// ============================================================================
#define PIN_RELAY 4
#define PIN_BTN   6

bool relayOn = false;

void setRelay(bool on);

void setup() {
  pinMode(PIN_RELAY, OUTPUT);
  digitalWrite(PIN_RELAY, LOW);        // safe state first, before anything else
  pinMode(PIN_BTN, INPUT_PULLUP);
  Serial.begin(115200);
  uint32_t tw = millis();
  while (!Serial && millis() - tw < 5000) delay(10);   // native USB: wait for Serial Monitor
  delay(300);
  Serial.println("\n==== T5 RELAY + BUTTON TEST ====");
  Serial.println("Relay starts OFF. Did it click during reset? It should NOT.");
  Serial.println("Commands: 1 = ON, 0 = OFF, t = click test. Button toggles the relay.");
}

void loop() {
  if (Serial.available()) {
    char c = Serial.read();
    if (c == '1') setRelay(true);
    if (c == '0') setRelay(false);
    if (c == 't') {
      for (int i = 0; i < 5; i++) { setRelay(true); delay(600); setRelay(false); delay(600); }
    }
  }

  static bool lastBtn = HIGH;
  static uint32_t lastChange = 0;
  bool b = digitalRead(PIN_BTN);
  if (b != lastBtn && millis() - lastChange > 40) {
    lastChange = millis();
    lastBtn = b;
    if (b == LOW) {
      Serial.println("Button PRESSED");
      setRelay(!relayOn);
    }
  }
}

void setRelay(bool on) {
  relayOn = on;
  digitalWrite(PIN_RELAY, on ? HIGH : LOW);
  Serial.printf("Relay %s  (module LED should be %s, COM-NO %s)\n", on ? "ON " : "OFF",
                on ? "lit" : "dark", on ? "closed" : "open");
}
