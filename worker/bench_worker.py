"""
Smart IoT PCB Repair Bench - PC / cloud worker (replaces cloud_worker.py)
EEM 602, University of Bahrain - Khuram Munawar

What it does
  * logs every run to CSV files in ./bench_data (no InfluxDB needed)
  * builds the golden baseline from the last 3 healthy runs of each board
  * learns tau, delta-T limit, fast-rise and over-current limits from those runs
    and publishes them as a profile the dashboard can load into the ESP32
  * Layer 3: Isolation Forest trained on the healthy runs scores every live
    sample and sends TRIP to the bench on a confirmed anomaly
  * golden-board subtraction of thermal frames -> hotspot zones + heat-map image
  * uploads one row per run and each learned golden profile to ThingSpeak
  * optional: also writes to InfluxDB if you pass --influx-url

Private values (topic, access code, ThingSpeak keys) are read from
secrets_worker.txt next to this script (copy secrets_worker_example.txt).

Run
  python bench_worker.py                          (public broker broker.hivemq.com)
  python bench_worker.py --broker localhost       (Mosquitto on this PC)
"""
import argparse
import base64
import csv
import io
import json
import os
import sys
import hashlib
import queue
import threading
import time
import urllib.parse
import urllib.request
from collections import deque
from datetime import datetime

import numpy as np
import paho.mqtt.client as mqtt
from scipy.ndimage import gaussian_filter, label

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt  # noqa: E402

try:
    from sklearn.ensemble import IsolationForest
except ImportError:
    IsolationForest = None

# ----------------------------------------------------------------- settings
HERE = os.path.dirname(os.path.abspath(__file__))
SECRETS = {}
_sf = os.path.join(HERE, "secrets_worker.txt")
if os.path.exists(_sf):
    for _line in open(_sf, encoding="utf-8"):
        if "=" in _line and not _line.strip().startswith("#"):
            _k, _v = _line.split("=", 1)
            SECRETS[_k.strip()] = _v.strip()
else:
    print("[secrets] secrets_worker.txt not found - running without access code / ThingSpeak")

ap = argparse.ArgumentParser(description="Repair bench worker")
ap.add_argument("--broker", default=SECRETS.get("BROKER", "broker.hivemq.com"))
ap.add_argument("--port", type=int, default=int(SECRETS.get("PORT", "1883")))
ap.add_argument("--topic", default=SECRETS.get("TOPIC_BASE", "uob/eem602/khuram/bench"))
ap.add_argument("--data", default=SECRETS.get("DATA_DIR") or os.path.join(HERE, "..", "bench_data"))
ap.add_argument("--golden-runs", type=int, default=3)
ap.add_argument("--margin", type=float, default=15.0, help="C added to healthy steady-state rise for the limit")
ap.add_argument("--zone-thresh", type=float, default=3.0, help="C above golden that counts as a hotspot")
ap.add_argument("--no-ai", action="store_true", help="disable the Layer 3 trip (scores are still logged)")
ap.add_argument("--influx-url", default=None)
ap.add_argument("--influx-token", default="my-super-secret-auth-token")
ap.add_argument("--influx-org", default="uob_eem602")
ap.add_argument("--influx-bucket", default="repair_bench")
args = ap.parse_args()

BASE = args.topic.rstrip("/")
DATA = os.path.abspath(args.data)
ACCESS_CODE = SECRETS.get("ACCESS_CODE", "")
TS_RUNS_KEY = SECRETS.get("THINGSPEAK_RUNS_KEY", "")
TS_GOLD_KEY = SECRETS.get("THINGSPEAK_GOLDEN_KEY", "")
os.makedirs(os.path.join(DATA, "runs"), exist_ok=True)
os.makedirs(os.path.join(DATA, "heatmaps"), exist_ok=True)
GOLDEN_FILE = os.path.join(DATA, "golden_profiles_hw.json")
BOARDS_FILE = os.path.join(DATA, "boards.json")

AI_START_S = 10      # ignore the first seconds (power-on transient)
AI_DEBOUNCE = 4      # consecutive anomalous samples needed
STARTUP_S = 5

influx = None
if args.influx_url:
    try:
        from influxdb_client import InfluxDBClient, Point
        from influxdb_client.client.write_api import SYNCHRONOUS
        _ic = InfluxDBClient(url=args.influx_url, token=args.influx_token, org=args.influx_org, timeout=3000)
        influx = _ic.write_api(write_options=SYNCHRONOUS)
        print(f"[influx] writing to {args.influx_url}")
    except Exception as e:  # keep running without it
        print(f"[influx] disabled: {e}")


def now_iso():
    return datetime.now().strftime("%Y-%m-%d %H:%M:%S")


def append_csv(path, row, header):
    new = not os.path.exists(path)
    with open(path, "a", newline="") as f:
        w = csv.writer(f)
        if new:
            w.writerow(header)
        w.writerow(row)


# ----------------------------------------------------------------- ThingSpeak (cloud history)
# Free plan: one update every 15 s per channel, so uploads are queued and spaced.
ts_queue = queue.Queue()


def ts_worker():
    last = {}
    while True:
        key, fields, status, label = ts_queue.get()
        wait = 16 - (time.time() - last.get(key, 0))
        if wait > 0:
            time.sleep(wait)
        data = {"api_key": key, **{f"field{i}": v for i, v in fields.items() if v is not None and v != ""}}
        if status:
            data["status"] = status[:255]
        for attempt in range(4):
            try:
                req = urllib.request.Request("https://api.thingspeak.com/update.json",
                                             data=urllib.parse.urlencode(data).encode(), method="POST")
                with urllib.request.urlopen(req, timeout=15) as r:
                    body = r.read().decode()
                last[key] = time.time()
                if body.strip() not in ("0", ""):
                    print(f"[thingspeak] uploaded {label}")
                    break
                print(f"[thingspeak] rate-limited, retrying {label}")
            except Exception as e:
                print(f"[thingspeak] {label}: {e}")
            time.sleep(16)


def ts_send(key, fields, status, label):
    if key:
        ts_queue.put((key, fields, status, label))


threading.Thread(target=ts_worker, daemon=True).start()


def auth_ok(d):
    """Commands that change data must carry sha256(code ':' trigger_id) from the dashboard."""
    if not ACCESS_CODE:
        return True
    trig, auth = str(d.get("trigger_id", "")), str(d.get("auth", ""))
    if len(trig) < 2 or hashlib.sha256(f"{ACCESS_CODE}:{trig}".encode()).hexdigest() != auth.lower():
        print("[auth] refused a library command with a wrong or missing access code")
        return False
    try:
        if abs(time.time() - float(trig[1:]) / 1000.0) > 120:
            print("[auth] refused an old command (check the PC clocks)")
            return False
    except ValueError:
        return False
    return True


# ----------------------------------------------------------------- golden store
def load_golden():
    if os.path.exists(GOLDEN_FILE):
        try:
            with open(GOLDEN_FILE) as f:
                return json.load(f)
        except Exception:
            print("[golden] file unreadable, starting empty")
    return {}


golden = load_golden()          # board -> {"runs": [...], "profile": {...}}
boards = {}                     # board -> {"name", "description", "supply_v", "notes", "created"}
if os.path.exists(BOARDS_FILE):
    try:
        boards = json.load(open(BOARDS_FILE))
    except Exception:
        print("[boards] file unreadable, starting empty")
current_unit = {}               # board -> unit/serial last sent by the dashboard
models = {}                     # board -> IsolationForest
runs = {}                       # run_id -> live record


def save_golden():
    tmp = GOLDEN_FILE + ".tmp"
    with open(tmp, "w") as f:
        json.dump(golden, f)
    os.replace(tmp, GOLDEN_FILE)


def features(rows):
    """rows: list of [t, dt, slope, current] -> [smooth dt, slope, current] for t >= AI_START_S"""
    X, hist = [], deque(maxlen=3)
    for t, dt, slope, cur in rows:
        hist.append(dt)
        if t >= AI_START_S:
            X.append([float(np.mean(hist)), slope, cur])
    return np.array(X)


def compute_profile(board):
    g = golden.get(board)
    if not g or not g["runs"]:
        return None
    curves = []
    for r in g["runs"]:
        tele = np.array(r["tele"], dtype=float)
        if len(tele) < 10:
            continue
        curves.append(tele)
    if not curves:
        return None
    t_end = int(min(c[-1, 0] for c in curves))
    grid = np.arange(1, t_end + 1)
    med_dt = np.median([np.interp(grid, c[:, 0], c[:, 1]) for c in curves], axis=0)
    med_i = np.median([np.interp(grid, c[:, 0], c[:, 3]) for c in curves], axis=0)

    sm = np.convolve(med_dt, np.ones(3) / 3, mode="same")
    slope = np.gradient(sm)
    mask = (grid > STARTUP_S) & (grid < t_end - 1) & (slope > 0.02)
    tau, ss, method = None, None, "63.2% rule"
    if mask.sum() >= 6:
        b, a = np.polyfit(sm[mask], slope[mask], 1)          # slope = a + b*dT,  b = -1/tau
        pred = a + b * sm[mask]
        ss_res = np.sum((slope[mask] - pred) ** 2)
        ss_tot = np.sum((slope[mask] - slope[mask].mean()) ** 2) + 1e-9
        r2 = 1 - ss_res / ss_tot
        if b < -1e-4 and r2 > 0.5:
            tau = -1.0 / b
            ss = a * tau
            method = f"slope fit (R2={r2:.2f})"
    if tau is None:
        ss = float(np.max(sm))
        idx = np.argmax(sm >= 0.632 * ss)
        tau = float(grid[idx]) if idx > 0 else 30.0
    tau = float(np.clip(tau, 5, 600))
    ss = float(max(ss, np.max(sm)))

    tele_all = np.vstack(curves)
    after = tele_all[tele_all[:, 0] > STARTUP_S]
    max_slope = float(np.max(after[:, 2])) if len(after) else 0.5
    max_i = float(np.max(tele_all[:, 3]))
    prof = {
        "board_id": board,
        "golden_runs": len(g["runs"]),
        "tau_s": round(tau, 1),
        "tau_method": method,
        "steady_delta_t_c": round(ss, 1),
        "safe_delta_t_limit": round(float(np.clip(ss + args.margin, 5, 85)), 1),
        "dtdt_fast": round(float(np.clip(2.0 * max_slope, 0.5, 10)), 2),
        "overcurrent_limit_ma": round(float(np.clip(max(1.5 * max_i, max_i + 60), 20, 750)), 0),
        "healthy_current_ma": round(float(np.median(med_i)), 1),
        "warn_lead_s": round(float(np.clip(tau, 20, 90)), 0),
        "curve_t": grid.tolist(),
        "curve_dt": [round(float(v), 2) for v in med_dt],
        "updated": now_iso(),
    }
    g["profile"] = prof

    if IsolationForest is not None:
        X = np.vstack([features(r["tele"]) for r in g["runs"] if len(r["tele"]) > AI_START_S])
        if len(X) >= 20:
            models[board] = IsolationForest(n_estimators=100, contamination=0.01, random_state=42).fit(X)
    return prof


def publish_profile(client, board):
    prof = golden.get(board, {}).get("profile")
    if prof:
        client.publish(f"{BASE}/profile/{board}", json.dumps(prof), qos=1, retain=True)


def save_boards():
    tmp = BOARDS_FILE + ".tmp"
    with open(tmp, "w") as f:
        json.dump(boards, f, indent=1)
    os.replace(tmp, BOARDS_FILE)


def publish_golden_counts(client):
    counts = {b: len(v.get("runs", [])) for b, v in golden.items()}
    client.publish(f"{BASE}/golden_status", json.dumps(counts), qos=1, retain=True)
    lib = {}
    for b in sorted(set(boards) | set(golden)):
        info = dict(boards.get(b, {"name": b}))
        info["golden_runs"] = counts.get(b, 0)
        info["has_profile"] = bool(golden.get(b, {}).get("profile"))
        lib[b] = info
    client.publish(f"{BASE}/boards", json.dumps(lib), qos=1, retain=True)


def golden_frame_at(board, t):
    g = golden.get(board)
    if not g or not g["runs"]:
        return None
    per_run = []
    for r in g["runs"]:
        ts = sorted(int(k) for k in r["frames"].keys())
        if not ts:
            continue
        if t <= ts[0]:
            f = np.array(r["frames"][str(ts[0])])
        elif t >= ts[-1]:
            f = np.array(r["frames"][str(ts[-1])])
        else:
            i = int(np.searchsorted(ts, t, side="right")) - 1
            t0, t1 = ts[i], ts[i + 1]
            w = (t - t0) / (t1 - t0)
            f = (1 - w) * np.array(r["frames"][str(t0)]) + w * np.array(r["frames"][str(t1)])
        per_run.append(f)
    if not per_run:
        return None
    return np.median(np.stack(per_run), axis=0), len(per_run)


# ----------------------------------------------------------------- heat map image
def render(client, run, t, gold, cur, diff, zones, title):
    fig, axs = plt.subplots(1, 3, figsize=(13.5, 3.8))
    vmax = max(10.0, float(np.max(cur)) if cur is not None else 10.0)
    panels = [(gold, f"Golden median ({run['n_gold']} runs) t={t}s", "inferno", vmax),
              (cur, f"Board under test t={t}s", "inferno", vmax),
              (diff, title, "hot", max(5.0, float(np.max(diff)) if diff is not None else 5.0))]
    for ax, (img, ttl, cmap, vm) in zip(axs, panels):
        if img is None:
            img = np.zeros((24, 32))
        im = ax.imshow(img, cmap=cmap, vmin=0, vmax=vm)
        ax.set_title(ttl, fontsize=10)
        plt.colorbar(im, ax=ax, fraction=0.046)
    for k, z in enumerate(zones, 1):
        axs[2].plot(z["col"], z["row"], "co", ms=10, mfc="none", mew=2)
        axs[2].text(z["col"] + 1, z["row"], f"Z{k} +{z['excess']:.1f}C", color="cyan", fontsize=8)
    plt.tight_layout()
    buf = io.BytesIO()
    fig.savefig(buf, format="png", dpi=100)
    path = os.path.join(DATA, "heatmaps", f"{run['run_id']}.png")
    with open(path, "wb") as f:
        f.write(buf.getvalue())
    plt.close(fig)
    client.publish(f"{BASE}/heatmap_img", base64.b64encode(buf.getvalue()).decode(), qos=0, retain=True)


# ----------------------------------------------------------------- handlers
def get_run(data):
    rid = str(data["run_id"])
    if rid not in runs:
        runs[rid] = {"run_id": rid, "board": str(data["board_id"]), "mode": str(data.get("run_mode", "test")),
                     "tele": [], "frames": {}, "hist": deque(maxlen=3), "streak": 0, "ai_trip_sent": False,
                     "first_warn": None, "first_ai": None, "min_ttl": None, "zones": [], "n_gold": 0,
                     "scores": [], "unit": current_unit.get(str(data["board_id"]), "")}
    return runs[rid]


def on_telemetry(client, d):
    if d.get("run_id") in (None, "idle"):
        return
    run = get_run(d)
    t = int(d["t_s"])
    dt = float(d["max_delta_t_c"])
    slope = float(d.get("dT_dt") or 0.0)
    cur = float(d["current_ma"])
    ttl = d.get("time_to_limit_s")
    run["tele"].append([t, dt, slope, cur])
    run["hist"].append(dt)
    if ttl is not None:
        run["min_ttl"] = ttl if run["min_ttl"] is None else min(run["min_ttl"], ttl)
    if str(d.get("state", "")).startswith("WARNING") and run["first_warn"] is None:
        run["first_warn"] = t

    # ---- Layer 3: Isolation Forest
    score = None
    model = models.get(run["board"])
    if model is not None and t >= AI_START_S:
        x = [[float(np.mean(run["hist"])), slope, cur]]
        score = round(float(model.decision_function(x)[0]), 3)
        run["streak"] = run["streak"] + 1 if score < 0 else 0
        if run["streak"] >= AI_DEBOUNCE and run["first_ai"] is None:
            run["first_ai"] = t
        prof = golden.get(run["board"], {}).get("profile", {})
        lead = float(prof.get("warn_lead_s", 60))
        confirmed = run["streak"] >= AI_DEBOUNCE and ttl is not None and float(ttl) <= lead
        if confirmed and run["mode"] != "healthy" and not args.no_ai and not run["ai_trip_sent"]:
            run["ai_trip_sent"] = True
            cause = (f"LAYER 3 EDGE-AI TRIP: Isolation Forest anomaly for {run['streak']} samples "
                     f"(score {score}) and limit predicted in {ttl} s")
            client.publish(f"{BASE}/cmd", json.dumps({"action": "TRIP", "layer": 3, "run_id": run["run_id"],
                                                      "cause": cause, "trigger_id": f"ai-{run['run_id']}"}))
            print(f"\n>>> {cause}\n")
        client.publish(f"{BASE}/anomaly", json.dumps({"run_id": run["run_id"], "t_s": t, "score": score,
                                                      "streak": run["streak"]}))
    run["scores"].append(score)

    row = [now_iso(), run["board"], run["run_id"], run["mode"], t, d.get("ambient_c"), dt, slope, cur,
           d.get("bus_v"), ttl, score, d.get("hot_row"), d.get("hot_col"), d.get("state")]
    header = ["time", "board_id", "run_id", "run_mode", "t_s", "ambient_c", "max_delta_t_c", "dT_dt",
              "current_ma", "bus_v", "time_to_limit_s", "anomaly_score", "hot_row", "hot_col", "state"]
    append_csv(os.path.join(DATA, "runs", f"{run['run_id']}.csv"), row, header)
    append_csv(os.path.join(DATA, "telemetry_all.csv"), row, header)
    print(f"[{run['mode']:>7}] {run['run_id']} t={t:3d}s dT={dt:5.1f}C slope={slope:+.2f} I={cur:6.1f}mA "
          f"TTL={ttl} AI={score} {d.get('state')}", flush=True)

    if influx is not None:
        try:
            p = (Point("bench_telemetry").tag("board_id", run["board"]).tag("run_id", run["run_id"])
                 .tag("run_mode", run["mode"]).field("max_delta_t_c", dt).field("dT_dt", slope)
                 .field("current_ma", cur).field("time_to_limit_s", float(ttl) if ttl is not None else -1.0)
                 .field("anomaly_score", score if score is not None else 0.0))
            influx.write(bucket=args.influx_bucket, org=args.influx_org, record=p)
        except Exception as e:
            print(f"[influx] {e}")


def on_frame(client, d):
    if d.get("run_mode") == "preview" or d.get("run_id") in (None, "preview", "idle"):
        return
    run = get_run(d)
    t = int(d["t_s"])
    cur = np.array(d["delta_t_matrix"], dtype=float)
    if cur.shape != (24, 32):
        print(f"[frame] wrong shape {cur.shape}, ignored")
        return
    run["frames"][str(t)] = np.round(cur, 2).tolist()
    board = run["board"]

    if run["mode"] == "healthy":
        n = len(golden.get(board, {}).get("runs", [])) + 1
        run["n_gold"] = n - 1
        render(client, run, t, None, cur, None, [], f"Enrolling healthy run {n} of {args.golden_runs}")
        return

    res = golden_frame_at(board, t)
    if res is None:
        render(client, run, t, None, cur, None, [], f"No golden baseline yet for {board}")
        return
    gold, run["n_gold"] = res
    diff = np.maximum(0.0, cur - gold)
    sm = gaussian_filter(diff, sigma=0.75)
    lab, n = label(sm > args.zone_thresh, structure=np.ones((3, 3)))   # 8-connected zones
    zones = []
    for z in range(1, n + 1):
        pts = np.argwhere(lab == z)
        if len(pts) < 2:
            continue
        r, c = pts.mean(axis=0)
        zones.append({"row": int(round(r)), "col": int(round(c)), "pixels": int(len(pts)),
                      "excess": round(float(diff[pts[:, 0], pts[:, 1]].max()), 1)})
    zones.sort(key=lambda z: -z["excess"])
    run["zones"] = zones
    title = f"FAIL: {len(zones)} suspect zone(s)" if zones else f"PASS (mean diff {np.mean(np.abs(cur - gold)):.2f} C)"
    render(client, run, t, gold, cur, diff, zones, title)
    print(f"[golden] {run['run_id']} t={t}s {title} " + " ".join(f"Z({z['row']},{z['col']})+{z['excess']}C" for z in zones))
    client.publish(f"{BASE}/golden_result", json.dumps({"run_id": run["run_id"], "t_s": t, "zones": zones,
                                                        "status": title}))


def on_run_end(client, d):
    rid = str(d["run_id"])
    run = runs.pop(rid, None)
    if run is None:
        return
    outcome = str(d.get("outcome"))
    tele = np.array(run["tele"]) if run["tele"] else np.zeros((0, 4))
    summary = [now_iso(), run["board"], run["unit"], rid, run["mode"], outcome, d.get("t_end_s"), d.get("layer"),
               d.get("cause"), round(float(tele[:, 1].max()), 1) if len(tele) else None,
               round(float(tele[:, 3].max()), 1) if len(tele) else None,
               round(float(tele[:, 3].mean()), 1) if len(tele) else None,
               run["first_warn"], run["first_ai"], run["min_ttl"],
               "; ".join(f"({z['row']},{z['col']}) +{z['excess']}C" for z in run["zones"]), run["n_gold"]]
    append_csv(os.path.join(DATA, "runs_summary.csv"), summary,
               ["time", "board_id", "unit", "run_id", "run_mode", "outcome", "t_end_s", "trip_layer", "cause",
                "max_delta_t_c", "max_current_ma", "mean_current_ma", "first_warning_t_s",
                "first_ai_flag_t_s", "min_ttl_s", "hotspot_zones", "golden_runs_used"])
    print(f"\n=== RUN END {rid}: {outcome} at t={d.get('t_end_s')}s  {d.get('cause')}")
    tripped = outcome == "tripped"
    ts_send(TS_RUNS_KEY, {1: summary[9], 2: summary[10], 3: d.get("t_end_s") if tripped else None,
                          4: d.get("layer") if tripped else None, 5: 0 if tripped else 1,
                          6: run["first_warn"], 7: run["first_ai"], 8: len(run["zones"])},
            f"{run['board']}" + (f" / unit {run['unit']}" if run["unit"] else "") +
            f" | {run['mode']} | {rid} | {d.get('cause')}", f"run {rid}")

    if run["mode"] == "healthy" and outcome == "completed":
        if len(run["frames"]) < 3 or len(run["tele"]) < 15:
            print("[golden] run too short or frames missing - not stored")
            return
        g = golden.setdefault(run["board"], {"runs": []})
        g["runs"].append({"run_id": rid, "frames": run["frames"], "tele": run["tele"]})
        g["runs"] = g["runs"][-args.golden_runs:]
        prof = compute_profile(run["board"])
        save_golden()
        publish_golden_counts(client)
        publish_profile(client, run["board"])
        print(f">>> [GOLDEN] {run['board']}: {len(g['runs'])}/{args.golden_runs} healthy runs stored")
        if prof:
            name = boards.get(run["board"], {}).get("name", run["board"])
            ts_send(TS_GOLD_KEY, {1: prof["tau_s"], 2: prof["steady_delta_t_c"], 3: prof["safe_delta_t_limit"],
                                  4: prof["overcurrent_limit_ma"], 5: prof["dtdt_fast"], 6: prof["golden_runs"]},
                    f"{run['board']} ({name}) golden profile {prof['golden_runs']}/{args.golden_runs}",
                    f"golden profile {run['board']}")
            print(f"    tau={prof['tau_s']}s ({prof['tau_method']})  steady dT={prof['steady_delta_t_c']}C  "
                  f"limit={prof['safe_delta_t_limit']}C  fast={prof['dtdt_fast']}C/s  OC={prof['overcurrent_limit_ma']}mA"
                  f"  AI={'trained' if run['board'] in models else 'not trained'}\n")


def on_alert(client, d):
    append_csv(os.path.join(DATA, "alerts.csv"),
               [now_iso(), d.get("board_id"), d.get("run_id"), d.get("type"), d.get("layer"), d.get("t_s"), d.get("cause")],
               ["time", "board_id", "run_id", "type", "layer", "t_s", "cause"])
    print(f"\n>>> [{str(d.get('type', 'alert')).upper()}] {d.get('cause')}\n", flush=True)


def on_worker_cmd(client, d):
    if not auth_ok(d):
        return
    act = d.get("action")
    board = d.get("board_id")
    if act == "ADD_BOARD" and board:
        board = str(board).strip()
        boards[board] = {"name": str(d.get("name") or board), "description": str(d.get("description", "")),
                         "supply_v": d.get("supply_v", 5.0), "notes": str(d.get("notes", "")),
                         "created": boards.get(board, {}).get("created", now_iso())}
        save_boards()
        publish_golden_counts(client)
        print(f"[boards] saved {board}: {boards[board]['name']}")
    elif act == "DELETE_BOARD" and board:
        boards.pop(board, None)
        golden.pop(board, None)
        models.pop(board, None)
        save_golden()
        save_boards()
        client.publish(f"{BASE}/profile/{board}", b"", retain=True)
        publish_golden_counts(client)
        print(f"[boards] deleted {board} and its golden data (run logs are kept)")
    elif act == "RESET_GOLDEN" and board:
        golden.pop(board, None)
        models.pop(board, None)
        save_golden()
        client.publish(f"{BASE}/profile/{board}", b"", retain=True)    # clear retained profile
        publish_golden_counts(client)
        print(f"[golden] baseline for {board} cleared")


def on_connect(client, userdata, flags, reason_code, properties=None):
    print(f"[mqtt] connected to {args.broker}:{args.port}, listening on {BASE}/#", flush=True)
    client.subscribe(f"{BASE}/#")
    publish_golden_counts(client)
    for b in golden:
        publish_profile(client, b)


def on_message(client, userdata, msg):
    topic = msg.topic
    if topic.endswith(("/heatmap_img", "/golden_status", "/anomaly", "/golden_result", "/boards")) or "/profile/" in topic:
        return
    try:
        if not msg.payload:
            return
        d = json.loads(msg.payload.decode())
        if topic.endswith("/telemetry"):
            on_telemetry(client, d)
        elif topic.endswith("/frames"):
            on_frame(client, d)
        elif topic.endswith("/run_end"):
            on_run_end(client, d)
        elif topic.endswith("/alerts"):
            on_alert(client, d)
        elif topic.endswith("/worker"):
            on_worker_cmd(client, d)
        elif topic.endswith("/config") and d.get("source") == "dashboard" and d.get("board_id"):
            current_unit[str(d["board_id"])] = str(d.get("unit_id", ""))
    except Exception as e:                       # one bad message must never stop the worker
        print(f"[error] {topic}: {e}", flush=True)


def main():
    for b in list(golden):
        compute_profile(b)
    print(f"[golden] loaded {len(golden)} board(s) from {GOLDEN_FILE}")
    print(f"[setup] data folder {DATA} | topic {BASE} | access code {'set' if ACCESS_CODE else 'NOT set'} | "
          f"ThingSpeak {'on' if (TS_RUNS_KEY or TS_GOLD_KEY) else 'off'}")
    if IsolationForest is None:
        print("[ai] scikit-learn not installed - Layer 3 disabled (pip install scikit-learn)")
    try:
        client = mqtt.Client(mqtt.CallbackAPIVersion.VERSION2, client_id=f"bench_worker_{os.getpid()}")
    except AttributeError:                       # paho-mqtt 1.x
        client = mqtt.Client(client_id=f"bench_worker_{os.getpid()}")
    client.on_connect = on_connect
    client.on_message = on_message
    client.reconnect_delay_set(1, 10)
    while True:
        try:
            client.connect(args.broker, args.port, 30)
            break
        except Exception as e:
            print(f"[mqtt] cannot reach {args.broker}:{args.port} ({e}); retrying in 5 s")
            time.sleep(5)
    try:
        client.loop_forever()
    except KeyboardInterrupt:
        print("bye")
        sys.exit(0)


if __name__ == "__main__":
    main()
