"""
Turns the logged bench data into figures and a results table for the final report.
Run after your tests:   python make_report_plots.py
Output: bench_data/report_figures/*.png  and  bench_data/report_figures/results_table.csv
"""
import csv
import json
import os
import sys

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt  # noqa: E402

DATA = sys.argv[1] if len(sys.argv) > 1 else "bench_data"
OUT = os.path.join(DATA, "report_figures")
os.makedirs(OUT, exist_ok=True)

golden = {}
gfile = os.path.join(DATA, "golden_profiles_hw.json")
if os.path.exists(gfile):
    golden = json.load(open(gfile))


def fnum(x):
    try:
        return float(x)
    except (TypeError, ValueError):
        return None


summary = []
sfile = os.path.join(DATA, "runs_summary.csv")
if not os.path.exists(sfile):
    sys.exit(f"No {sfile} yet - run some tests with bench_worker.py first.")
with open(sfile) as f:
    summary = list(csv.DictReader(f))

for s in summary:
    path = os.path.join(DATA, "runs", f"{s['run_id']}.csv")
    if not os.path.exists(path):
        continue
    rows = list(csv.DictReader(open(path)))
    if len(rows) < 3:
        continue
    t = [int(r["t_s"]) for r in rows]
    dt = [float(r["max_delta_t_c"]) for r in rows]
    cur = [float(r["current_ma"]) for r in rows]

    fig, ax = plt.subplots(figsize=(8, 4.2))
    ax.plot(t, dt, color="#c0392b", lw=2, label="hotspot rise (this run)")
    prof = golden.get(s["board_id"], {}).get("profile")
    if prof and s["run_mode"] != "healthy":
        ax.plot(prof["curve_t"], prof["curve_dt"], "--", color="#2e7d32", lw=1.5, label="golden median (healthy)")
        ax.axhline(prof["safe_delta_t_limit"], color="#555", lw=1, ls=":", label=f"limit +{prof['safe_delta_t_limit']} C")
    ax.set_xlabel("time since power-on (s)")
    ax.set_ylabel("rise above ambient (C)")
    ax2 = ax.twinx()
    ax2.plot(t, cur, color="#1f5fa8", lw=1, alpha=0.7, label="supply current")
    ax2.set_ylabel("current (mA)")
    for key, col, txt, yf in (("first_ai_flag_t_s", "#7b3fa0", "AI flag", 0.97),
                              ("first_warning_t_s", "#e69500", "warning", 0.90)):
        v = fnum(s.get(key))
        if v is not None:
            ax.axvline(v, color=col, lw=1.2)
            ax.text(v, ax.get_ylim()[1] * yf, f" {txt} {v:.0f}s", color=col, fontsize=8, va="top")
    if s["outcome"] == "tripped":
        te = fnum(s["t_end_s"])
        ax.axvline(te, color="black", lw=1.5)
        ax.text(te, ax.get_ylim()[1] * 0.83, f" power cut {te:.0f}s (L{s['trip_layer']})", fontsize=8, va="top")
    h1, l1 = ax.get_legend_handles_labels()
    h2, l2 = ax2.get_legend_handles_labels()
    ax.legend(h1 + h2, l1 + l2, fontsize=8, loc="lower right", frameon=False)
    ax.set_title(f"{s['board_id']} - {s['run_mode']} run - {s['outcome']}", fontsize=10, loc="left")
    ax.spines["top"].set_visible(False)
    ax2.spines["top"].set_visible(False)
    fig.tight_layout()
    fig.savefig(os.path.join(OUT, f"{s['run_id']}.png"), dpi=150)
    plt.close(fig)
    print("figure:", s["run_id"])

with open(os.path.join(OUT, "results_table.csv"), "w", newline="") as f:
    w = csv.writer(f)
    w.writerow(["Run", "Board", "Unit", "Type", "Outcome", "Power cut at (s)", "Layer", "Max rise (C)", "Max current (mA)",
                "Warning at (s)", "AI flag at (s)", "Hotspot zones"])
    for s in summary:
        w.writerow([s["run_id"], s["board_id"], s.get("unit", ""), s["run_mode"], s["outcome"],
                    s["t_end_s"] if s["outcome"] == "tripped" else "", s["trip_layer"] if s["outcome"] == "tripped" else "",
                    s["max_delta_t_c"], s["max_current_ma"], s["first_warning_t_s"], s["first_ai_flag_t_s"], s["hotspot_zones"]])
print("table :", os.path.join(OUT, "results_table.csv"))
