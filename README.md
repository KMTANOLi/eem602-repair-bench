# Smart IoT PCB Repair Bench

EEM 602 Internet of Things project, University of Bahrain — Khuram Munawar.

A repair bench that powers a circuit board under test, watches it with a 32×24 thermal camera and a current sensor, predicts overheating, and cuts the power before the board is damaged. Every board type gets a **golden profile** recorded from a known-good unit, and faulty units are compared against it to locate the faulty area.

**Live dashboard:** https://kmtanoli.github.io/eem602-repair-bench/
(The topic and access code are not published. Viewers without the code get a view-only screen.)

## System
```
 ESP32-S3 bench (edge)                         Cloud                                  Users
 ┌──────────────────────────┐   MQTT    ┌───────────────────────┐   WebSocket   ┌──────────────────┐
 │ MLX90640 thermal camera  │ ────────► │ HiveMQ cloud broker   │ ◄──────────►  │ Dashboard        │
 │ INA226 current sensor    │ ◄──────── │                       │               │ (GitHub Pages)   │
 │ relay power switch       │           └───────────┬───────────┘               └──────────────────┘
 │ Layers 0,1,2,4 on device │  HTTPS                │
 │ phone alerts (ntfy)      │ ───────► ntfy ──► technician's phone
 └──────────────────────────┘                       │
                                       ┌────────────┴────────────┐   HTTPS   ┌──────────────────┐
                                       │ bench_worker.py (PC)    │ ────────► │ ThingSpeak       │
                                       │ golden profiles, Layer 3│           │ run results,     │
                                       │ Isolation Forest, CSV   │           │ golden profiles  │
                                       └─────────────────────────┘           └──────────────────┘
```

| Layer | Where | What it does |
|---|---|---|
| 0 | edge | Remote STOP or local button stop |
| 1 | edge (hardware) | INA226 over-current alert opens the relay from an interrupt |
| 2 | edge | Fast thermal rise, current surge, hard ΔT ceiling |
| 3 | PC worker | Isolation Forest trained on the board's golden runs sends TRIP |
| 4 | edge | Time-to-limit prediction (first-order thermal model), cut if not acknowledged |

## Folders
- `index.html` — the dashboard (also served by GitHub Pages)
- `firmware/Repair_Bench_S3` — bench firmware. Copy `secrets_example.h` to `secrets.h` and fill it in
- `firmware/tests` — T1–T5 hardware test sketches
- `worker` — `bench_worker.py`, `bench_emulator.py`, `make_report_plots.py`. Copy `secrets_worker_example.txt` to `secrets_worker.txt`
- `bench_data` — logged runs, golden profiles, heat maps (snapshots pushed after test sessions)
- `docs` — bring-up guide and wiring diagram

`secrets.h` and `secrets_worker.txt` are excluded by `.gitignore`.
