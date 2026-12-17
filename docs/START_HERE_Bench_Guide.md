# Smart IoT PCB Repair Bench - hardware bring-up guide

Follow the steps in order. Each step has a **pass check**. Don't move on until it passes.
Total time is about 2–2.5 hours, most of it in Steps 9–10 (three golden runs need cool-down time).

| Folder | What's inside |
|---|---|
| `firmware/tests` | T1–T5: one small sketch per part |
| `firmware/Repair_Bench_S3` | The final bench firmware. Edit only `config.h` |
| `worker` | `bench_worker.py` (golden baseline, AI Layer 3, CSV logs), `bench_emulator.py` (fake bench, no hardware), `make_report_plots.py` (report figures), `mosquitto_bench.conf` |
| `index.html` | `index.html`: double-click to open. No Node-RED, Docker or InfluxDB needed |
| `docs/Wiring_Diagram.png` | Full wiring |

---

## 0. What changed from the midterm design (and why)

* **Board is an ESP32-S3**, so the pins moved. GPIO 34 doesn't exist on the S3, and GPIO 26 belongs to the flash/PSRAM.

  | Signal | Old ESP32 | ESP32-S3 |
  |---|---|---|
  | SDA (camera, bus A) | 21 | **8** |
  | SCL (camera, bus A) | 22 | **9** |
  | SDA (INA226, bus B) | 21 (shared) | **15** |
  | SCL (INA226, bus B) | 22 (shared) | **16** |
  | Relay IN | 26 | **4** |
  | INA226 ALE | 34 | **5** |
  | Start button | 27 | **6** |

* **The old firmware would not have compiled.** It used `CURRENT_OVER`, but the library name is `INA226_CURRENT_OVER`. It also stopped all protection whenever MQTT dropped. The new firmware protects with or without the network.
* **The INA226 module keeps its 0.1 Ω shunt.** That measures up to about 0.8 A, and the 9 V 300 mA adapter can't push more than that anyway, so no shunt swap is needed.
* **No MING stack needed.** The ESP32 talks to an MQTT broker: either the free public HiveMQ broker, or Mosquitto on your laptop. `bench_worker.py` logs to CSV files. The dashboard is one HTML file.
* **Layer 3 (Isolation Forest) runs in `bench_worker.py`**, trained on your 3 real healthy runs, and sends `TRIP` to the bench. Layers 1, 2 and 4 stay on the ESP32. Say this in the report: the model runs on the gateway, and the trip is executed on the edge.
* **τ, the ΔT limit, the fast-rise limit and the over-current limit are learned** automatically from the 3 golden runs (TTL notes method 2: slope-vs-ΔT fit).

---

## 1. Parts and test board (10 min)

You need:
* ESP32-S3, MLX90640, INA226 module, one relay module, buck module, 9 V adapter
* Jumper wires, a breadboard or perfboard, a USB-C data cable
* Two 22 Ω 0.5 W resistors, one 10 kΩ resistor, one push button (optional), a multimeter

**Test board (the "PCB" under test):** solder **two 22 Ω resistors in series**, a few cm apart, on a small piece of perfboard. Add a jumper wire J that can short across **one** of them.

| Board state | Circuit at 5 V | Current | Power per resistor | Meaning |
|---|---|---|---|---|
| **Healthy** (J open) | 44 Ω | ~114 mA | ~0.28 W each (under the 0.5 W rating) | warms up and settles |
| **Faulty** (J closed) | 22 Ω | ~227 mA | ~1.14 W in the remaining resistor (2.3× rating) | thermal runaway: the bench must cut it |

This copies a real "shorted component" fault: more current, plus a new hotspot in a different place. That gives the golden comparison something to find.

> ⚠ Don't run the faulty board without the bench protecting it. A 0.5 W resistor at 1.1 W gets hot enough to burn skin and char the board. Keep a hand near the adapter plug as your manual kill switch.

---

## 2. Arduino IDE setup (15 min, one time)

1. Install **Arduino IDE 2.x**.
2. Go to *File → Preferences → Additional boards manager URLs* and paste:
   `https://espressif.github.io/arduino-esp32/package_esp32_index.json`
3. In *Boards Manager*, install **esp32 by Espressif Systems** (latest; these files were compiled against 4.0.0).
4. In *Library Manager*, install:
   * **Adafruit MLX90640** (click *Install all* when it asks about dependencies)
   * **INA226_WE** by Wolfgang Ewald
   * **PubSubClient** by Nick O'Leary
   * **ArduinoJson** by Benoit Blanchon (version 7)
5. Set these options in the *Tools* menu:
   * Board: **ESP32S3 Dev Module**
   * USB CDC On Boot: **Disabled**
   * Flash Size: **16MB (128Mb)**
   * PSRAM: **OPI PSRAM**
   * Partition Scheme: **16M Flash (3MB APP/9.9MB FATFS)**
   * Upload Speed: 921600
6. Plug the USB-C cable into the port next to the **CH343P** chip (marked COM / USB-to-serial), not the "USB/OTG" port. Pick that COM port under *Tools → Port*.
   * If no port appears, install the **WCH CH343 driver** and try a different cable (some cables are charge-only).
   * If upload says *Failed to connect*: hold **BOOT**, tap **RST**, release BOOT, then upload again.

---

## 3. T1 – ESP32-S3 alone (10 min)

ESP32 on USB only, nothing else connected.

1. Open `T1_Board_Check.ino` and edit `WIFI_SSID`, `WIFI_PASS` and `MQTT_HOST` at the top.
   * **WiFi:** must be 2.4 GHz. University WiFi (WPA2-Enterprise) won't work. Use your **phone hotspot**. On iPhone, turn on *Maximize Compatibility*.
   * **MQTT_HOST:** keep `broker.hivemq.com` for now.
2. Upload, then open the Serial Monitor at **115200**.

**Pass:**
* Flash 16 MB, PSRAM 8 MB
* Your network is in the scan list and shows `CONNECTED  IP ...`
* `Broker broker.hivemq.com:1883 -> REACHABLE`

If PSRAM shows 0, the PSRAM option is wrong. That's harmless for this project, but set it to OPI. The on-board RGB LED may stay dark. On some boards the "RGB" solder pad must be bridged first. It's only cosmetic.

---

## 4. Wire the I²C sensors, then T2 (15 min)

**Unplug USB first. Do every wiring change with power off.**

Each sensor has its own I²C bus and its own power pins, so no wire is shared and single female-female jumpers are enough. The board has two 3V3 pins and several GND pins.

| ESP32-S3 pin | Goes to |
|---|---|
| **3V3** (first pin) | MLX VCC |
| **GND** (any) | MLX GND |
| **GPIO 8** | MLX SDA |
| **GPIO 9** | MLX SCL |
| **3V3** (second pin) | INA226 VCC |
| **GND** (another one) | INA226 GND |
| **GPIO 15** | INA226 SDA |
| **GPIO 16** | INA226 SCL |

Power both sensors from **3V3, never 5 V**. The INA226 board's pull-up resistors connect to its VCC, so 5 V on VCC would put 5 V on the ESP32's I²C pins.

Upload `T2_I2C_Scan.ino`. **Pass:** `MLX90640 on bus A: OK   INA226 on bus B: OK`.

If nothing is found:
* Check that GND is common.
* Check SDA and SCL aren't swapped.
* Check each part alone by unplugging the other.

---

## 5. T3 – Thermal camera (15 min)

Upload `T3_Thermal_Camera.ino`. The Serial Monitor shows a 32×24 text heat map plus numbers.

**Pass:**
* Ambient about 20–30 °C.
* Your hand about 20 cm away makes a bright `@#%` patch. `max` rises to about 30–34 °C.
* The hot pixel's row/col moves when you move your hand.
* `read` takes about 250–550 ms.

Then aim the camera:
1. Mount the camera **8–10 cm above the test board**, lens pointing straight down. Closer is better for small parts. At 15 cm each pixel covers about 4–5 mm, so a small resistor fills less than one pixel and reads too cold.
2. Power the healthy test board from the buck at 5 V by hand for 1 minute, without the relay yet.
3. Check the two resistors show as two separate warm spots on the map.
4. **Tape the board and the camera stand down and mark their positions.** The golden comparison only works if the board sits in the same place every run.

Type `f` + Enter to dump one frame as CSV. That's handy for a report figure.

If you see `getFrame error`, re-seat the wires and keep them short, under 20 cm.

---

## 6. Power path, INA226 and T4 (20 min)

1. **Set the buck before connecting anything to its output.**
   1. Plug in the adapter.
   2. Turn the brass trimmer on the blue pot until the **multimeter** reads **5.00 V** at OUT+ / OUT−. Don't trust the module's display.
   3. Unplug the adapter.
2. Wire the power path (see `docs/Wiring_Diagram.png`):
   * buck **OUT+** → INA226 **IN+**
   * INA226 **IN−** → relay **COM** (for T4, go straight to the test board +)
   * relay **NO** → test board **+**
   * test board **−** → buck **OUT−**
   * INA226 **VBS** → INA226 **IN−**
   * **buck OUT− → ESP32 GND** (common ground: essential)
   * **10 kΩ** from INA226 **ALE** to **3V3**, and **ALE → GPIO 5**
3. Upload `T4_INA226_Current.ino`.

**Pass:**
* With no load, about 0 mA and about 5.0 V.
* With the healthy board, **about 110–118 mA** and about 4.9 V. Check: 5 V ÷ 44 Ω = 114 mA.
* Type `a80` + Enter. The current is now above 80 mA, so the line shows **`ALERT (LOW)`**. That's Layer 1's hardware signal working.
* Type `a350` + Enter, then `r` + Enter. The alert clears.

If the current reads negative, IN+ and IN− are swapped.

---

## 7. Relay, button and T5 (10 min)

1. Set the relay's jumper to **H**.
2. Wire relay **DC+ → buck OUT+ (5 V)**, **DC− → GND**, **IN → GPIO 4**.
3. Wire the button between **GPIO 6** and **GND**.
4. Leave the test board disconnected from NO for now.
5. Upload `T5_Relay_Button.ino`.

**Pass:**
* The relay **doesn't click** while the ESP32 resets.
* Typing `1` turns the relay LED on, makes a click, and your multimeter shows continuity between COM and NO. Typing `0` turns it off.
* The button toggles the relay.

Then connect **NO → test board +**. Type `1`: the board is powered through the relay. Type `0`: it's off.

---

## 8. Broker, worker and dashboard (15 min)

Pick **one** broker option.

**Option A: public HiveMQ broker (fastest, needs internet)**
* ESP32 and laptop both need internet. Simplest: both on the phone hotspot.
* `config.h`: leave `MQTT_HOST "broker.hivemq.com"`
* Worker: `python bench_worker.py`
* Dashboard broker: *HiveMQ public broker*

**Option B: Mosquitto on the laptop (works offline, best for the live demo)**
1. Install Mosquitto for Windows from mosquitto.org.
2. Stop its background service so port 1883 is free: run `net stop mosquitto` in an **Administrator** Command Prompt.
3. In the `worker` folder, run:
   `"C:\Program Files\mosquitto\mosquitto.exe" -c mosquitto_bench.conf -v`
4. Allow it through Windows Firewall when asked (Private networks).
5. Run `ipconfig` and note the laptop's IPv4 address on the hotspot/WiFi, for example 192.168.43.20. Put that in `config.h` → `MQTT_HOST`.
6. Worker: `python bench_worker.py --broker localhost`
7. Dashboard broker: *Mosquitto on this PC*

Then:
1. `cd worker` and run `pip install -r requirements.txt` (once).
2. Start the worker (command above). Leave this window open. It prints every sample and writes `bench_data\`.
3. Double-click `index.html`, choose the broker, and click **Connect**. The header should show `broker: connected`.

**Optional check without hardware:** run `python bench_emulator.py` (add `--broker localhost` for Option B) and press START in the dashboard. A fake bench answers. **Close the emulator before Step 9**, or it will answer alongside the real ESP32.

---

## 9. Bench firmware and first powered checks (20 min)

1. Open `Repair_Bench_S3.ino`. `config.h` opens as a second tab.
2. Edit `WIFI_SSID`, `WIFI_PASS` and `MQTT_HOST`. Leave `TOPIC_BASE` as it is, unless you also change it in the dashboard and use `--topic` for the worker.
3. Upload and open the Serial Monitor.

**Pass:**
* `MLX90640: OK   INA226: OK`
* `MQTT connected`
* Dashboard shows `bench: online <ip>`
* The thermal panel shows a **live preview** every 2.5 s. Use it to fine-tune the camera aim.

Safety checks, healthy board connected:

| Test | How | Expected |
|---|---|---|
| Relay + logging | Run type **Test run**, Duration 30, Limit 60, Fast rise 5, Over-current 350, **START** | Relay clicks, about 114 mA, ΔT rising, chart draws. Completes at 30 s ("No golden baseline yet" is normal) |
| Layer 0 remote | START, then **EMERGENCY STOP** | Relay opens, log shows `LAYER 0 REMOTE CUTOFF` |
| Layer 0 local | START, then press the bench button | `LAYER 0 LOCAL STOP` |
| Layer 1 hardware | Set Over-current **80 mA**, START | Trips almost immediately: `LAYER 1 HARDWARE OVER-CURRENT`. Set it back to **350** |

---

## 10. Golden enrolment: 3 healthy runs (about 25 min)

1. Healthy board (J open), board ID e.g. `RES-LOAD-01`.
2. Run type **Golden enrolment**, Duration **120**, Limit **60**, Fast rise **5**, Over-current **350**. These are deliberately loose so that a healthy run never trips; the real limits are learned from these runs.
3. Click **START** and don't touch anything for 2 minutes.
4. **Cool down:** wait until the preview's `max` drops back to about +1 °C (3–5 minutes; a small fan helps). Every run must start cold.
5. Repeat for runs 2 and 3. Don't move the board or camera between runs.

After run 3, the worker prints something like:
`tau=..s (slope fit) steady dT=..C limit=..C fast=..C/s OC=..mA AI=trained`.
The dashboard header shows `golden: RES-LOAD-01 3/3`, and the chart shows the green dashed golden curve.

Click **Use learned values from golden runs**. The limits now come from your board, not guesses.

> If a healthy run trips, the limit is too low or the ambient changed. Click **Clear golden baseline** and redo all 3.

---

## 11. Fault tests (about 20 min)

Close jumper J. Run type **Test run**. Let it cool between runs.

| Run | Settings | What should happen |
|---|---|---|
| F1: short caught by current | Learned values as loaded | Fault draws about 227 mA, against a learned over-current limit of about 175 mA. **Layer 1 hardware trip within milliseconds** of power-on. This is the correct result for a hard short |
| F2: fault that only shows as heat | Set Over-current back to **350**, so only the thermal layers can act. Don't press anything | Fast heating. **Power cut** by Layer 2 (fast rise, likely about 6–8 s), Layer 3 (Isolation Forest) or Layer 4 (no ACK within 12 s), whichever triggers first. Golden comparison shows **FAIL** with a hotspot zone on the overloaded resistor |
| F3: technician acknowledges | As F2, Fast rise **5**. Press **ACK** when the warning flashes | The run continues under watch until Layer 3 or the Layer 2 hard limit cuts it |
| F4: healthy re-test | Open J again, learned values, Test run | Runs the full time, PASS, no zones. Shows there are no false trips |

**To show a specific layer** in a run, temporarily raise the other limits before START:
* Layer 4 alone: raise *Fast rise* to 5, and start the worker with `--no-ai`.
* Layer 2 hard limit: press ACK, and raise *Fast rise*.

Note which layer tripped and when. Those numbers go in your results table.

---

## Cloud setup (once): broker, access code, ThingSpeak, GitHub, phone alerts

This replaces the plain public-topic setup in Steps 8–9.

| Part | Service | Where its settings live |
|---|---|---|
| MQTT messaging | HiveMQ public cloud broker `broker.hivemq.com` | secret **topic** in `secrets.h` / `secrets_worker.txt` |
| Control security | **Access code**: the dashboard sends only `sha256(code:time)`, commands older than 2 min are refused | `ACCESS_CODE` in both secrets files |
| Cloud history | ThingSpeak: Run Results **3623583**, Golden Profiles **3623585** | Write API keys in `secrets_worker.txt` |
| Dashboard | GitHub Pages: `https://kmtanoli.github.io/eem602-repair-bench/` | `index.html` |
| Phone alerts | ntfy app | `NTFY_TOPIC` in `secrets.h` |

1. **Choose your access code**, e.g. 6–10 letters and numbers. Put the **same** code in:
   - `firmware/Repair_Bench_S3/secrets.h` → `#define ACCESS_CODE "..."`
   - `worker/secrets_worker.txt` → `ACCESS_CODE=...`
2. **ThingSpeak keys:** open each channel → **API Keys** → copy the **Write API Key** into `secrets_worker.txt` (`THINGSPEAK_RUNS_KEY=` for 3623583, `THINGSPEAK_GOLDEN_KEY=` for 3623585).
3. **Upload the firmware** from `firmware/Repair_Bench_S3` (usual four Tools settings). Your WiFi, the new secret topic and your ntfy topic are already in `secrets.h`.
4. **Start the worker:** `cd worker` then `python bench_worker.py`. The first line must say `access code set | ThingSpeak on` and show the same topic as `secrets.h`.
5. **Dashboard:** open the GitHub Pages link (or `index.html`). Broker: *HiveMQ public broker*. Type the **topic root** (`TOPIC_BASE` from `secrets.h`) and your **access code**, tick *remember on this device*, then **Connect**.
   - Without the code the page is **view-only**: START, ACK and the PCB library are disabled. EMERGENCY STOP always works.
   - A wrong code shows `Refused ...: wrong access code` in the event log.
6. **Check ThingSpeak:** after a run ends, the worker prints `[thingspeak] uploaded run ...`, and a new point appears on channel 3623583. Uploads are spaced 16 s apart (free-plan limit).

**Publishing the dashboard and data to GitHub (GitHub Desktop):**
1. GitHub Desktop → *File → Clone repository* → `KMTANOLi/eem602-repair-bench` → choose a local folder.
2. Copy everything from `Final Hardware\5_GitHub_Repo\eem602-repair-bench\` into that folder (including the hidden `.gitignore`).
3. GitHub Desktop now lists the files. Check that **`secrets.h` and `secrets_worker.txt` are NOT in the list**, write a summary ("bench v1") → **Commit to main** → **Push origin**.
4. On github.com: repository → **Settings → Pages** → Source *Deploy from a branch*, Branch **main / (root)** → Save. The link works after 1–2 minutes.
5. After each test session: open GitHub Desktop, it lists the new `bench_data` files → Commit → Push. That is your cloud data snapshot.

From now on, **work from the cloned folder** (firmware, worker and data all live there). The old numbered folders in `Final Hardware` are no longer used.

**Operation without a reference board:** Layers 1, 2 and 4 protect without a golden profile; set the limits by hand (normal current from the schematic + 30–50 %, ΔT limit about 40–50 °C, fast rise 1.5–2 °C/s). A golden profile saved earlier for the same board type can be reused from the PCB library, or a repaired unit can be enrolled as the new golden.

---

## 12. Get the report material (5 min)

```
cd worker
python make_report_plots.py
```

* `bench_data\report_figures\*.png`: one figure per run. Shows ΔT vs golden curve, the limit, current, and the warning, AI-flag and power-cut times.
* `bench_data\report_figures\results_table.csv`: the results table (outcome, cut time, layer, max ΔT, current, hotspot zones).
* `bench_data\heatmaps\<run>.png`: the golden / test / residual heat map at the last frame of each run.
* `bench_data\runs\<run>.csv` and `alerts.csv`: raw data.

Take phone photos of the bench, with the camera stand and wiring, for the report and slides.

---

## Troubleshooting

| Problem | Fix |
|---|---|
| No COM port | Use the CH343 USB-C port, a data cable, and the WCH CH343 driver |
| `MQTT connect failed, rc=-2` | Wrong `MQTT_HOST`; laptop firewall (Option B); or no internet (Option A) |
| Dashboard stays "broker: offline" | Option B: Mosquitto not running with `mosquitto_bench.conf` (it needs the port 9001 line). Option A: no internet |
| Bench online but no golden image | `bench_worker.py` isn't running, or it uses a different broker or topic |
| `Cannot start: INA226 ALERT line is held LOW` | The 10 kΩ pull-up is missing, or a latched alert. Press START again. Check ALE wiring |
| Trips at once on every run | Over-current too low; the startup inrush; or the fast-rise limit is too low. Load the learned values |
| Healthy run ΔT is only 2–3 °C | Camera too far away, or not aimed at the resistors. Move it to 8 cm and check with the preview |
| ESP32 resets when the relay clicks | Adapter overloaded or a loose ground. Make sure the ESP32 is on laptop USB, not on the buck |
| Values look like nonsense (hundreds of °C) | Your sensor may be an MLX90641 (16×12). Check the label on the can |
