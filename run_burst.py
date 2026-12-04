#!/usr/bin/env python3
"""
Loss-burst analysis: why SSA has a worse mean AoI and max but a much better p99 than CSMA.

Runs P1 SSA (final) and P1 CSMA (final), both with the final P2, with the same flags as
run_final.py. Reads p1_exact_drop_reasons.csv, which has one row per (cycle, receiver,
Top-7 neighbour within 50 m). For each link it splits the cycle sequence into runs of
consecutive misses.

Reports, per scheme:
  miss rate; mean / p99 / max run length; lag-1 correlation of misses;
  share of all missed cycles that sit inside runs >= 5 / 10 / 20 cycles;
  share of link-time spent in gaps >= 5 / 10 / 20 cycles (this is what drives time-average AoI);
  share of missed cycles caused by the worst 1 % / 10 % of links;
  drop reasons inside long runs (>= 10 cycles) vs short runs;
  for SSA: share of long-run cycles where receiver and sender used the same P1 slot
           (half-duplex: neither can hear the other until one of them reselects).

Outputs:
  results/burst_summary_n{N}_t{T}_s{S}.csv
  results/burst_runlen_n{N}_t{T}_s{S}.csv
  figures/final/burst_runlength_n{N}.png
Pushes them to GitHub main unless --no-push.

Usage:  NS3_DIR=~/ns-3-local python3 run_burst.py [--nodes 100] [--simtime 5] [--seed 1] [--no-push]
"""
import argparse
import collections
import csv
import math
import statistics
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
ap.add_argument("--keep", help="copy the raw per-link CSVs of each run into this directory")
ap.add_argument("--from-dir", help="skip the runs; analyse raw CSVs kept earlier with --keep")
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

if not a.skip_build and not a.from_dir:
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
run_root = os.path.join(NS3_DIR, f"burst_runs_{os.getpid()}")


def run(name):
    d = os.path.join(run_root, name)
    os.makedirs(d, exist_ok=True)
    fl = " ".join(f"--{k}={v}" for k, v in sorted(SCHEMES[name].items()))
    p = subprocess.run(["./ns3", "run", "--no-build", "--cwd", d,
                        f"scratch/lr-wpan-swarm {COMMON} {fl} --rngRun={a.seed} --verifyLog=true"],
                       cwd=NS3_DIR, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    if not os.path.exists(os.path.join(d, "p1_exact_drop_reasons.csv")):
        print(p.stdout[-3000:])
        sys.exit(f"{name} run failed")
    return name, d


def pct(xs, q):
    xs = sorted(xs)
    if not xs:
        return float("nan")
    return xs[min(len(xs) - 1, int(q * len(xs)))]


def analyse(name, d):
    # link -> {epoch: (ok, reason, interferers)}
    links = collections.defaultdict(dict)
    with open(os.path.join(d, "p1_exact_drop_reasons.csv"), newline="") as f:
        for r in csv.DictReader(f):
            links[(int(r["Receiver"]), int(r["Sender"]))][int(r["Epoch"])] = (
                r["Status"] == "SUCCESS", r["ExactReason"], int(r["CoChannelDrones"]))
    slot = {}   # (epoch, node) -> P1 slot (SSA only)
    p = os.path.join(d, "verify_p1_tx.csv")
    if os.path.exists(p):
        with open(p, newline="") as f:
            for r in csv.DictReader(f):
                slot[(int(r["epoch"]), int(r["sender"]))] = int(r["slot"])

    pos = {}    # (epoch, node) -> (x, y, z)
    p = os.path.join(d, "verify_p1_pos.csv")
    if os.path.exists(p):
        with open(p, newline="") as f:
            for r in csv.DictReader(f):
                pos[(int(r["epoch"]), int(r["node"]))] = (float(r["x"]), float(r["y"]), float(r["z"]))
    users = collections.defaultdict(list)   # (epoch, slot) -> nodes transmitting in it
    for (e, n), s in slot.items():
        if s >= 0:
            users[(e, s)].append(n)
    hid = []    # long-run SSA misses: (dist interferer->sender, dist interferer->receiver, dist sender->receiver)

    def dist(e, u, v):
        a_, b_ = pos.get((e, u)), pos.get((e, v))
        return math.dist(a_, b_) if a_ and b_ else None

    runs = []          # (length, is_leading) of each miss run; a run ends at a success or when the link leaves the Top-7
    gaps = []          # cycles between consecutive successes on a contiguous link
    ages = []          # age in cycles at each evaluation (cycles since last success, or since the link entered the Top-7)
    per_link_miss = []
    n_obs = n_miss = n_mm = n_prev_miss = 0
    miss_interf = 0
    long_reason, short_reason = collections.Counter(), collections.Counter()
    long_cyc = long_interf = long_sameslot = 0
    for (rx, tx), ep in links.items():
        lm = 0
        segs, seg = [], []
        for e in sorted(ep):                       # split into contiguous Top-7 stays
            if seg and e != seg[-1] + 1:
                segs.append(seg)
                seg = []
            seg.append(e)
        if seg:
            segs.append(seg)
        for seg in segs:
            last_ok = None
            age = 0
            cur = []
            prev_miss = None

            def close(cur, leading):
                if not cur:
                    return
                L = len(cur)
                runs.append((L, leading))
                nonlocal_c = 0
                for e in cur:
                    (long_reason if L >= 10 else short_reason)[ep[e][1]] += 1
                if L >= 10:
                    counts[0] += L
                    for e in cur:
                        counts[1] += ep[e][2] > 0
                        s1, s2 = slot.get((e, rx)), slot.get((e, tx))
                        counts[2] += (s1 is not None and s1 >= 0 and s1 == s2)
                        s = slot.get((e, tx))
                        if s is not None and s >= 0 and pos:
                            others = [n for n in users[(e, s)] if n not in (tx, rx)]
                            if others:
                                near = min(others, key=lambda n: dist(e, n, rx) or 1e9)
                                hid.append((dist(e, near, tx), dist(e, near, rx), dist(e, tx, rx)))

            counts = [0, 0, 0]
            for e in seg:
                ok, _, nint = ep[e]
                n_obs += 1
                age += 1
                if prev_miss is not None:
                    n_prev_miss += prev_miss
                    n_mm += prev_miss and not ok
                if ok:
                    close(cur, last_ok is None)
                    cur = []
                    if last_ok is not None:
                        gaps.append(e - last_ok)
                    last_ok = e
                    age = 0
                else:
                    n_miss += 1
                    lm += 1
                    miss_interf += nint > 0
                    cur.append(e)
                ages.append(age)
                prev_miss = 0 if ok else 1
            close(cur, last_ok is None)
            long_cyc += counts[0]
            long_interf += counts[1]
            long_sameslot += counts[2]
        per_link_miss.append(lm)

    lens = [L for L, _ in runs]
    tot_gap = sum(gaps)
    res = dict(scheme=name, links=len(links), observations=n_obs, miss_rate=n_miss / n_obs,
               p_miss_after_miss=n_mm / n_prev_miss if n_prev_miss else float("nan"),
               miss_with_interferer=miss_interf / n_miss if n_miss else float("nan"),
               runs=len(runs), run_mean=sum(lens) / len(lens) if lens else 0,
               run_p99=pct(lens, 0.99), run_max=max(lens) if lens else 0,
               long_runs=sum(1 for L in lens if L >= 10),
               long_runs_at_entry=sum(1 for L, lead in runs if L >= 10 and lead),
               mean_age_cycles=sum(ages) / len(ages),
               peak_p99_cycles=pct(gaps, 0.99), peak_max_cycles=max(gaps) if gaps else 0)
    for k in (2, 5, 10, 20):
        res[f"missed_in_runs_ge{k}"] = sum(L for L in lens if L >= k) / n_miss if n_miss else 0
        res[f"evals_age_ge{k}"] = sum(1 for x in ages if x >= k) / len(ages)
        res[f"peaks_ge{k}"] = sum(1 for g in gaps if g >= k) / len(gaps) if gaps else 0
    pl = sorted(per_link_miss, reverse=True)
    for frac in (0.01, 0.10):
        k = max(1, int(round(frac * len(pl))))
        res[f"miss_share_worst{int(frac * 100)}pct_links"] = sum(pl[:k]) / n_miss if n_miss else 0
    res["long_run_with_interferer"] = long_interf / long_cyc if long_cyc else float("nan")
    res["long_run_sameslot"] = long_sameslot / long_cyc if long_cyc else float("nan")
    if hid:
        h = [x for x in hid if None not in x]
        res["long_miss_with_slotmate"] = len(hid) / long_cyc if long_cyc else float("nan")
        res["slotmate_to_sender_m_median"] = statistics.median(x[0] for x in h)
        res["slotmate_to_receiver_m_median"] = statistics.median(x[1] for x in h)
        res["sender_to_receiver_m_median"] = statistics.median(x[2] for x in h)
        res["slotmate_farther_than_receiver_from_sender"] = sum(1 for x in h if x[0] > x[2]) / len(h)
    res["reasons_long_runs"] = ";".join(f"{k}:{v}" for k, v in long_reason.most_common(4))
    res["reasons_short_runs"] = ";".join(f"{k}:{v}" for k, v in short_reason.most_common(4))
    return res, lens, gaps


if a.from_dir:
    done = [(n, os.path.join(a.from_dir, n)) for n in SCHEMES]
else:
    os.makedirs(run_root, exist_ok=True)
    with ThreadPoolExecutor(max_workers=2) as ex:
        done = list(ex.map(run, SCHEMES))
    if a.keep:
        for n, d in done:
            os.makedirs(os.path.join(a.keep, n), exist_ok=True)
            for fn in ("p1_exact_drop_reasons.csv", "verify_p1_tx.csv", "verify_p1_pos.csv"):
                shutil.copy(os.path.join(d, fn), os.path.join(a.keep, n, fn))

summary, dists = [], {}
for name, d in done:
    res, runs, gaps = analyse(name, d)
    summary.append(res)
    dists[name] = (runs, gaps)
    print(f"{name}: miss {res['miss_rate']:.3f}, P(miss|miss) {res['p_miss_after_miss']:.3f}, "
          f"run mean {res['run_mean']:.2f} p99 {res['run_p99']} max {res['run_max']}, "
          f"interferer in long runs {res['long_run_with_interferer']:.3f}, long runs at entry {res['long_runs_at_entry']}/{res['long_runs']}")
if not a.from_dir:
    shutil.rmtree(run_root, ignore_errors=True)

os.makedirs(os.path.join(PROJECT_DIR, "results"), exist_ok=True)
sum_path = os.path.join(PROJECT_DIR, "results", f"burst_summary_{TAG}.csv")
with open(sum_path, "w", newline="") as f:
    w = csv.DictWriter(f, fieldnames=list(summary[0].keys()))
    w.writeheader()
    for r in summary:
        w.writerow({k: (f"{v:.5f}" if isinstance(v, float) else v) for k, v in r.items()})
run_path = os.path.join(PROJECT_DIR, "results", f"burst_runlen_{TAG}.csv")
with open(run_path, "w", newline="") as f:
    w = csv.writer(f)
    w.writerow(["scheme", "kind", "length_cycles", "count"])
    for name, (runs, gaps) in dists.items():
        for kind, xs in (("miss_run", runs), ("success_gap", gaps)):
            for L, c in sorted(collections.Counter(xs).items()):
                w.writerow([name, kind, L, c])
print(f"✓ {sum_path}\n✓ {run_path}")

# ---------------- figure ----------------
import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt

fig, axes = plt.subplots(1, 2, figsize=(11, 4.2))
colors = {"SSA": "#2a6fdb", "CSMA": "#d1495b"}
for name, (runs, gaps) in dists.items():
    res = next(r for r in summary if r["scheme"] == name)
    n = len(runs)
    cnt = collections.Counter(runs)
    Ls = sorted(cnt)
    ccdf, acc = [], n
    for L in Ls:
        ccdf.append(acc / n)
        acc -= cnt[L]
    axes[0].step(Ls, ccdf, where="post", color=colors[name], label=f"{name} (miss rate {res['miss_rate']:.1%})")
    qq = res["miss_rate"]
    ks = list(range(1, max(Ls) + 1))
    axes[0].plot(ks, [qq ** (k - 1) for k in ks], ls=":", color=colors[name], alpha=0.8,
                 label=f"{name} if misses were independent")
    # time share spent in gaps >= k
    tot = sum(gaps)
    gk = sorted(set(gaps))
    axes[1].step(gk, [sum(g for g in gaps if g >= k) / tot for k in gk], where="post", color=colors[name], label=name)
axes[0].set_yscale("log")
axes[0].set_ylim(1e-4, 1.5)
axes[0].set_xlabel("consecutive missed cycles (run length)")
axes[0].set_ylabel("P(run >= k)")
axes[0].set_title("Miss runs per Top-7 link")
axes[0].grid(alpha=0.3)
axes[0].legend(fontsize=8)
axes[1].set_yscale("log")
axes[1].set_ylim(1e-4, 1.5)
axes[1].set_xlabel("gap between receptions k (cycles of 19.8 ms)")
axes[1].set_ylabel("share of link-time in gaps >= k")
axes[1].set_title("Where the time-average AoI comes from")
axes[1].grid(alpha=0.3)
axes[1].legend(fontsize=8)
fig.suptitle(f"P1 loss bursts, {a.nodes} UAVs, {a.simtime:g} s, seed {a.seed}")
fig.tight_layout()
fig_path = os.path.join(PROJECT_DIR, "figures", "final", f"burst_runlength_n{a.nodes}.png")
os.makedirs(os.path.dirname(fig_path), exist_ok=True)
fig.savefig(fig_path, dpi=150)
print(f"✓ {fig_path}")

if a.no_push:
    sys.exit(0)
try:
    subprocess.run(["git", "pull", "--rebase", "--autostash", "origin", "main"], cwd=PROJECT_DIR, check=True)
    subprocess.run(["git", "add", "-f", "run_burst.py", os.path.relpath(sum_path, PROJECT_DIR),
                    os.path.relpath(run_path, PROJECT_DIR), os.path.relpath(fig_path, PROJECT_DIR)],
                   cwd=PROJECT_DIR, check=True)
    subprocess.run(["git", "commit", "-m", f"data: P1 loss-burst analysis SSA vs CSMA ({a.nodes} UAVs, {a.simtime:g} s, seed {a.seed})\n\n"
                    "Co-Authored-By: Claude Opus 5.5 <noreply@anthropic.com>"],
                   cwd=PROJECT_DIR, check=True)
    subprocess.run(["git", "push", "origin", "HEAD:main"], cwd=PROJECT_DIR, check=True)
    print("✓ Results pushed to GitHub")
except subprocess.CalledProcessError as e:
    print(f"⚠ Git upload failed ({e}); results are still saved locally in {PROJECT_DIR}")
