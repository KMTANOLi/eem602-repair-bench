"""
Bench emulator - pretends to be the ESP32-S3 bench (same topics and JSON as the
real firmware) so you can test the worker and dashboard with no hardware.
Stop it before you power the real ESP32, or both will answer the dashboard.

  python bench_emulator.py                      (public broker)
  python bench_emulator.py --broker localhost
  add --fast to run 5x faster than real time
"""
import argparse
import json
import math
import random
import threading
import time

import numpy as np
import paho.mqtt.client as mqtt

import os
_sec = {}
_sf = os.path.join(os.path.dirname(os.path.abspath(__file__)), "secrets_worker.txt")
if os.path.exists(_sf):
    for _l in open(_sf, encoding="utf-8"):
        if "=" in _l and not _l.strip().startswith("#"):
            _k, _v = _l.split("=", 1)
            _sec[_k.strip()] = _v.strip()
ap = argparse.ArgumentParser()
ap.add_argument("--broker", default=_sec.get("BROKER", "broker.hivemq.com"))
ap.add_argument("--port", type=int, default=int(_sec.get("PORT", "1883")))
ap.add_argument("--topic", default=_sec.get("TOPIC_BASE", "uob/eem602/khuram/bench"))
ap.add_argument("--fast", action="store_true")
args = ap.parse_args()
BASE = args.topic.rstrip("/")
STEP = 0.2 if args.fast else 1.0

S = {"board_id": "RES-LOAD-01", "run_mode": "healthy", "safe_delta_t_limit": 40.0, "overcurrent_limit_ma": 350.0,
     "tau_s": 40.0, "dtdt_fast": 1.5, "warn_lead_s": 45.0, "duration_s": 120}
cmd = {"start": False, "stop": False, "ack": False, "trip": None}
last_trigger = [None]
running = [False]

yy, xx = np.mgrid[0:24, 0:32]
SPOT_A = np.exp(-((yy - 12) ** 2 + (xx - 16) ** 2) / 2.5)     # the load resistor
SPOT_B = np.exp(-((yy - 6) ** 2 + (xx - 24) ** 2) / 2.0)      # second part that fails in "fault" mode


def on_connect(c, u, f, rc, p=None):
    c.subscribe(f"{BASE}/config")
    c.subscribe(f"{BASE}/cmd")
    c.publish(f"{BASE}/status", json.dumps({"online": True, "fw": "emulator", "ip": "sim", "mlx_ok": True,
                                            "ina_ok": True, "board_id": S["board_id"]}), retain=True)
    print("[emu] connected; waiting for START from the dashboard")


def on_message(c, u, m):
    try:
        d = json.loads(m.payload.decode())
    except Exception:
        return
    if d.get("source") == "edge":
        return
    if not running[0]:
        for k in S:
            if k in d:
                S[k] = d[k] if k in ("board_id", "run_mode") else float(d[k])
    a = d.get("action")
    if a:
        if d.get("trigger_id") and d.get("trigger_id") == last_trigger[0]:
            return
        last_trigger[0] = d.get("trigger_id")
        if a == "START":
            cmd["start"] = True
        elif a == "STOP":
            cmd["stop"] = True
        elif a == "ACK":
            cmd["ack"] = True
        elif a == "TRIP":
            cmd["trip"] = (d.get("layer", 3), d.get("cause", "LAYER 3"))


cl = mqtt.Client(mqtt.CallbackAPIVersion.VERSION2, client_id=f"emu_{random.randint(100, 999)}")
cl.on_connect = on_connect
cl.on_message = on_message
cl.will_set(f"{BASE}/status", json.dumps({"online": False}), retain=True)
cl.connect(args.broker, args.port, 30)
cl.loop_start()


def pub(topic, d):
    d["source"] = "edge"
    cl.publish(f"{BASE}/{topic}", json.dumps(d))


def frame_msg(rid, mode, t, grid, amb):
    pub("frames", {"board_id": S["board_id"], "run_id": rid, "run_mode": mode, "t_s": t, "ambient_c": amb,
                   "delta_t_matrix": np.round(grid, 1).tolist()})


def run_once(n):
    mode, board = S["run_mode"], S["board_id"]
    rid = f"{board}-emu-{n:02d}"
    lim, tau, dur = S["safe_delta_t_limit"], S["tau_s"], int(S["duration_s"])
    amb = 24.0 + random.uniform(-0.3, 0.3)
    a = b = 0.0
    hist, smooth_h = [], []
    warn = acked = False
    warn_t = None
    prev_i = None
    fast_n = hot_n = 0
    for k in ("stop", "ack"):
        cmd[k] = False
    cmd["trip"] = None
    running[0] = True
    pub("alerts", {"board_id": board, "run_id": rid, "type": "start", "layer": 0, "t_s": 0, "cause": f"Run {rid} started ({mode})"})
    end = ("completed", 0, "Run completed with no trips")
    t = 0
    for t in range(1, dur + 1):
        fault = mode != "healthy" and t >= 20
        target_a = 28.0 * (1.9 if fault else 1.0) * random.gauss(1, 0.01)
        target_b = 26.0 if fault else 0.0
        a += (target_a - a) / 35.0
        b += (target_b - b) / 15.0
        grid = a * SPOT_A + b * SPOT_B + np.random.normal(0, 0.25, (24, 32))
        grid = np.maximum(grid, 0)
        dt = float(grid.max())
        cur = 120.0 * (1.38 if fault else 1.0) + random.gauss(0, 1.5)
        hist.append(dt)
        sm = float(np.mean(hist[-3:]))
        smooth_h.append(sm)
        slope = (sm - smooth_h[-4]) / 3.0 if len(smooth_h) >= 4 else 0.0
        ttl = None
        if sm < lim and slope > 0.03:
            tf = sm + tau * slope
            if tf > lim:
                ttl = -tau * math.log((tf - lim) / (tf - sm))
        trip = None
        if cmd["stop"]:
            trip = (0, "LAYER 0 REMOTE CUTOFF: emergency stop from dashboard")
        elif cmd["trip"]:
            trip = cmd["trip"]
        elif cur > S["overcurrent_limit_ma"]:
            trip = (1, f"LAYER 1 SOFTWARE OVER-CURRENT: {cur:.0f} mA")
        elif t > 5 and prev_i is not None and cur - prev_i > 200:
            trip = (2, "LAYER 2 CURRENT SURGE TRIP")
        else:
            fast_n = fast_n + 1 if (t > 5 and slope > S["dtdt_fast"]) else 0
            hot_n = hot_n + 1 if dt >= lim else 0
            if fast_n >= 2:
                trip = (2, f"LAYER 2 FAST SURGE TRIP: rapid rise {slope:.2f} C/s")
            elif hot_n >= 2:
                trip = (2, f"LAYER 2 HARD THERMAL LIMIT: delta-T +{dt:.1f} C")
            elif t > 5 and ttl is not None and ttl <= S["warn_lead_s"]:
                if not warn:
                    warn, warn_t = True, t
                    pub("alerts", {"board_id": board, "run_id": rid, "type": "warning", "layer": 4, "t_s": t,
                                   "cause": f"LAYER 4 WARNING: limit predicted in {ttl:.0f} s. Press ACK within 12 s"})
                elif not acked and t - warn_t >= 12:
                    trip = (4, "LAYER 4 UNACKNOWLEDGED TIMEOUT")
        if cmd["ack"] and warn and not acked:
            acked = True
            pub("alerts", {"board_id": board, "run_id": rid, "type": "ack", "layer": 4, "t_s": t, "cause": "Technician ACKNOWLEDGED"})
        prev_i = cur
        if trip:
            pub("alerts", {"board_id": board, "run_id": rid, "type": "trip", "layer": trip[0], "t_s": t, "cause": trip[1]})
            frame_msg(rid, mode, t, grid, amb)
            end = ("tripped", trip[0], trip[1])
            break
        state = ("WARNING-ACK" if acked else "WARNING") if warn else "RUNNING"
        pub("telemetry", {"board_id": board, "run_id": rid, "run_mode": mode, "t_s": t, "ambient_c": round(amb, 1),
                          "max_delta_t_c": round(dt, 1), "dT_dt": round(slope, 2), "current_ma": round(cur, 1),
                          "bus_v": 5.0, "time_to_limit_s": round(ttl, 1) if ttl is not None else None,
                          "hot_row": int(np.argmax(grid) // 32), "hot_col": int(np.argmax(grid) % 32),
                          "safe_delta_t_limit": lim, "switch": "ON", "state": state})
        if t % 5 == 0:
            frame_msg(rid, mode, t, grid, amb)
        print(f"[emu] {rid} t={t:3d} dT={dt:5.1f} slope={slope:+.2f} I={cur:6.1f} TTL={ttl} {state}")
        time.sleep(STEP)
    running[0] = False
    pub("run_end", {"board_id": board, "run_id": rid, "run_mode": mode, "outcome": end[0], "t_end_s": t,
                    "layer": end[1], "cause": end[2]})
    print(f"[emu] {rid} {end[0]}: {end[2]}")


n = 0
idle_t = 0
while True:
    if cmd["start"]:
        cmd["start"] = False
        n += 1
        threading.Thread(target=run_once, args=(n,)).start()
        time.sleep(0.5)
        while running[0]:
            time.sleep(0.2)
    if time.time() - idle_t > 2.5:
        idle_t = time.time()
        g = 0.4 * SPOT_A + np.random.normal(0, 0.2, (24, 32))
        frame_msg("preview", "preview", 0, np.maximum(g, 0), 24.0)
        pub("telemetry", {"board_id": S["board_id"], "run_id": "idle", "run_mode": "idle", "t_s": 0, "ambient_c": 24.0,
                          "max_delta_t_c": round(float(g.max()), 1), "dT_dt": 0, "current_ma": 0.3, "bus_v": 5.0,
                          "time_to_limit_s": None, "hot_row": 12, "hot_col": 16, "safe_delta_t_limit": S["safe_delta_t_limit"],
                          "switch": "OFF", "state": "IDLE"})
    time.sleep(0.1)
