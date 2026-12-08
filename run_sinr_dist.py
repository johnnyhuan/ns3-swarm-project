#!/usr/bin/env python3
"""
RSSI and SINR distributions of the Top-7 links (P1 SSA, P1 CSMA, P2).

Runs P1 SSA (final) and P1 CSMA (final), both with the final P2, with the same flags as
run_final.py. Reads p1_exact_drop_reasons.csv / p2_exact_drop_reasons.csv, which have one
row per (cycle, receiver, Top-7 neighbour within 50 m) with:
  Prx_dBm  = received signal power from the wanted sender (path loss only) -> "RSSI"
  SINR_dB  = Prx / (sum of all other transmissions overlapping the sender's packet + noise),
             noise = sensitivity - preamble lock threshold = -100 dBm
P2 is the same in both runs, so it is taken from the SSA run.

Outputs:
  results/sinr_dist_summary_n{N}_t{T}_s{S}.csv
  results/sinr_dist_hist_n{N}_t{T}_s{S}.csv   (1 dB bins, per scheme and status)
  figures/final/sinr_dist_n{N}.png
Pushes them to GitHub main unless --no-push.

Usage:  NS3_DIR=~/ns-3-local python3 run_sinr_dist.py [--nodes 100] [--simtime 5] [--seed 1] [--no-push]
"""
import argparse
import collections
import csv
import math
import os
import shutil
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

import run_final as rf   # flag sets and common arguments (module-level definitions only)

ap = argparse.ArgumentParser()
ap.add_argument("--nodes", type=int, default=100)
ap.add_argument("--simtime", type=float, default=5.0)
ap.add_argument("--seed", type=int, default=1)
ap.add_argument("--no-push", action="store_true")
ap.add_argument("--skip-build", action="store_true")
a = ap.parse_args()

PROJECT_DIR = os.path.dirname(os.path.abspath(__file__))
NS3_DIR = os.path.expanduser(os.environ.get("NS3_DIR", "~/ns-3-local"))
if not os.path.exists(os.path.join(NS3_DIR, "ns3")):
    sys.exit(f"ns-3 not found at {NS3_DIR} (set NS3_DIR)")
for rel in ([] if a.skip_build else ["scratch/lr-wpan-swarm.cc",
            "src/lr-wpan/model/lr-wpan-phy.cc", "src/lr-wpan/model/lr-wpan-phy.h",
            "src/lr-wpan/model/lr-wpan-csmaca.cc", "src/lr-wpan/model/lr-wpan-csmaca.h",
            "src/lr-wpan/model/lr-wpan-mac.cc", "src/lr-wpan/model/lr-wpan-mac.h"]):
    s, d = os.path.join(PROJECT_DIR, rel), os.path.join(NS3_DIR, rel)
    if os.path.exists(s) and os.path.abspath(s) != os.path.abspath(d):
        os.makedirs(os.path.dirname(d), exist_ok=True)
        shutil.copy(s, d)

if not a.skip_build:
    b = subprocess.run(["./ns3", "build", "scratch/lr-wpan-swarm"], cwd=NS3_DIR,
                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    if b.returncode != 0:
        print(b.stdout[-3000:])
        sys.exit("build failed")

COMMON = rf.COMMON.format(nodes=a.nodes, simtime=a.simtime)
SCHEMES = {
    "SSA": dict(rf.SSA_FINAL, **rf.P2_FINAL),
    "CSMA": dict(rf.CSMA_FINAL, **rf.P2_FINAL),
}
TAG = f"n{a.nodes}_t{a.simtime:g}_s{a.seed}"
run_root = os.path.join(NS3_DIR, f"sinr_runs_{os.getpid()}")
LOCK_DB = 6.0
SENS_DBM = -94.0


def run(name):
    d = os.path.join(run_root, name)
    os.makedirs(d, exist_ok=True)
    fl = " ".join(f"--{k}={v}" for k, v in sorted(SCHEMES[name].items()))
    p = subprocess.run(["./ns3", "run", "--no-build", "--cwd", d,
                        f"scratch/lr-wpan-swarm {COMMON} {fl} --rngRun={a.seed}"],
                       cwd=NS3_DIR, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    if not os.path.exists(os.path.join(d, "p1_exact_drop_reasons.csv")):
        print(p.stdout[-3000:])
        sys.exit(f"{name} run failed")
    return name, d


def load(path):
    rows = []
    with open(path, newline="") as f:
        for r in csv.DictReader(f):
            rows.append((float(r["Prx_dBm"]), float(r["SINR_dB"]), r["Status"] == "SUCCESS",
                         r["ExactReason"], int(r["CoChannelDrones"])))
    return rows


def pct(xs, q):
    xs = sorted(xs)
    return xs[min(len(xs) - 1, int(q * len(xs)))] if xs else float("nan")


with ThreadPoolExecutor(2) as ex:
    dirs = dict(ex.map(run, SCHEMES))

data = {
    "P1 SSA": load(os.path.join(dirs["SSA"], "p1_exact_drop_reasons.csv")),
    "P1 CSMA": load(os.path.join(dirs["CSMA"], "p1_exact_drop_reasons.csv")),
    "P2": load(os.path.join(dirs["SSA"], "p2_exact_drop_reasons.csv")),
}
shutil.rmtree(run_root, ignore_errors=True)

summary = []
for name, rows in data.items():
    rssi = [r[0] for r in rows]
    sinr = [r[1] for r in rows]
    fails = [r for r in rows if not r[2]]
    summary.append(dict(
        scheme=name, link_cycles=len(rows),
        success_rate=sum(r[2] for r in rows) / len(rows),
        rssi_p5=pct(rssi, 0.05), rssi_median=pct(rssi, 0.5), rssi_p95=pct(rssi, 0.95),
        share_rssi_below_sens=sum(x < SENS_DBM for x in rssi) / len(rows),
        sinr_p1=pct(sinr, 0.01), sinr_p5=pct(sinr, 0.05), sinr_median=pct(sinr, 0.5),
        share_sinr_below_lock=sum(x < LOCK_DB for x in sinr) / len(rows),
        share_interfered=sum(r[4] > 0 for r in rows) / len(rows),
        fails=len(fails),
        fails_with_sinr_below_lock=(sum(r[1] < LOCK_DB for r in fails) / len(fails)) if fails else float("nan"),
        top_fail_reasons=";".join(f"{k}:{v}" for k, v in collections.Counter(r[3] for r in fails).most_common(4)),
    ))

os.makedirs(os.path.join(PROJECT_DIR, "results"), exist_ok=True)
sum_path = os.path.join(PROJECT_DIR, "results", f"sinr_dist_summary_{TAG}.csv")
with open(sum_path, "w", newline="") as f:
    w = csv.DictWriter(f, fieldnames=list(summary[0].keys()))
    w.writeheader()
    for r in summary:
        w.writerow({k: (f"{v:.4f}" if isinstance(v, float) else v) for k, v in r.items()})
hist_path = os.path.join(PROJECT_DIR, "results", f"sinr_dist_hist_{TAG}.csv")
with open(hist_path, "w", newline="") as f:
    w = csv.writer(f)
    w.writerow(["scheme", "quantity", "status", "bin_dB", "count"])
    for name, rows in data.items():
        for qi, qn in ((0, "rssi_dBm"), (1, "sinr_dB")):
            for ok in (True, False):
                c = collections.Counter(math.floor(r[qi]) for r in rows if r[2] == ok)
                for b_, n in sorted(c.items()):
                    w.writerow([name, qn, "success" if ok else "fail", b_, n])
for r in summary:
    print(r)
print(f"✓ {sum_path}\n✓ {hist_path}")

# ---------------- figure ----------------
import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt

colors = {"P1 SSA": "#2a6fdb", "P1 CSMA": "#d1495b", "P2": "#2e9e5b"}
fig, axes = plt.subplots(1, 3, figsize=(15, 4.4))

# (a) RSSI histogram
bins = list(range(-96, -50))
for name, rows in data.items():
    axes[0].hist([r[0] for r in rows], bins=bins, histtype="step", lw=1.6, color=colors[name],
                 density=True, label=name)
axes[0].axvline(SENS_DBM, color="k", ls="--", lw=1)
axes[0].text(SENS_DBM + 0.5, axes[0].get_ylim()[1] * 0.55, "sensitivity\n-94 dBm", fontsize=8)
axes[0].set_xlabel("RSSI of wanted sender (dBm)")
axes[0].set_ylabel("share of Top-7 link-cycles (per dB)")
axes[0].set_title("(a) RSSI distribution")
axes[0].grid(alpha=0.3)
axes[0].legend(fontsize=8)

# (b) SINR CDF
for name, rows in data.items():
    xs = sorted(r[1] for r in rows)
    n = len(xs)
    below = sum(x < LOCK_DB for x in xs) / n
    axes[1].plot(xs, [(i + 1) / n for i in range(n)], color=colors[name], lw=1.6,
                 label=f"{name} ({below:.1%} below 6 dB)")
axes[1].axvline(LOCK_DB, color="k", ls="--", lw=1)
axes[1].text(LOCK_DB + 0.5, 0.03, "lock 6 dB", fontsize=8)
axes[1].set_yscale("log")
axes[1].set_ylim(1e-3, 1.05)
axes[1].set_xlim(-30, 40)
axes[1].set_xlabel("SINR (dB)")
axes[1].set_ylabel("P(SINR <= x)")
axes[1].set_title("(b) SINR CDF")
axes[1].grid(alpha=0.3, which="both")
axes[1].legend(fontsize=8, loc="lower right")

# (c) SINR histogram split by success / fail (P1 schemes)
sb = list(range(-30, 41))
for name in ("P1 SSA", "P1 CSMA"):
    rows = data[name]
    n = len(rows)
    ok = [r[1] for r in rows if r[2]]
    bad = [r[1] for r in rows if not r[2]]
    w_ok, w_bad = [1 / n] * len(ok), [1 / n] * len(bad)
    axes[2].hist(ok, bins=sb, weights=w_ok, histtype="step", lw=1.4, color=colors[name], label=f"{name} received")
    axes[2].hist(bad, bins=sb, weights=w_bad, histtype="stepfilled", alpha=0.35, color=colors[name],
                 label=f"{name} missed")
axes[2].axvline(LOCK_DB, color="k", ls="--", lw=1)
axes[2].set_yscale("log")
axes[2].set_xlabel("SINR (dB)")
axes[2].set_ylabel("share of link-cycles (per dB)")
axes[2].set_title("(c) P1 SINR: received vs missed")
axes[2].grid(alpha=0.3)
axes[2].legend(fontsize=7)

fig.suptitle(f"Top-7 links within 50 m, {a.nodes} UAVs, {a.simtime:g} s, seed {a.seed}  "
             f"(TX power: P1 SSA +7 dBm, P1 CSMA +5 dBm, P2 +5 dBm)")
fig.tight_layout()
fig_path = os.path.join(PROJECT_DIR, "figures", "final", f"sinr_dist_n{a.nodes}.png")
os.makedirs(os.path.dirname(fig_path), exist_ok=True)
fig.savefig(fig_path, dpi=150)
print(f"✓ {fig_path}")

if a.no_push:
    sys.exit(0)
try:
    subprocess.run(["git", "pull", "--rebase", "--autostash", "origin", "main"], cwd=PROJECT_DIR, check=True)
    subprocess.run(["git", "add", "-f", "run_sinr_dist.py", "scratch/lr-wpan-swarm.cc", os.path.relpath(sum_path, PROJECT_DIR),
                    os.path.relpath(hist_path, PROJECT_DIR), os.path.relpath(fig_path, PROJECT_DIR)],
                   cwd=PROJECT_DIR, check=True)
    subprocess.run(["git", "commit", "-m", f"fix(report): P2 Prx uses the channel model; RSSI / SINR distributions of Top-7 links, P1 SSA vs CSMA and P2 "
                    f"({a.nodes} UAVs, {a.simtime:g} s, seed {a.seed})\n\n"
                    "Co-Authored-By: Claude Opus 5.5 <noreply@anthropic.com>"],
                   cwd=PROJECT_DIR, check=True)
    subprocess.run(["git", "push", "origin", "HEAD:main"], cwd=PROJECT_DIR, check=True)
    print("✓ Results pushed to GitHub")
except subprocess.CalledProcessError as e:
    print(f"⚠ Git upload failed ({e}); results are still saved locally in {PROJECT_DIR}")
