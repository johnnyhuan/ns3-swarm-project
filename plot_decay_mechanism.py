#!/usr/bin/env python3
"""Explainer figure for the SSA RSSI-memory decay (no simulation data; follows the code in
scratch/lr-wpan-swarm.cc: every P1 cycle E[s] *= decay, then E[s] += sensed RSSI of slot s;
at reselection pick randomly among the 25 % lowest-E slots).
-> figures/final/decay_mechanism.png"""
import os

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt  # noqa: E402
from matplotlib.patches import FancyArrowPatch, FancyBboxPatch  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
OUT = os.path.join(HERE, "figures", "final")
os.makedirs(OUT, exist_ok=True)
BLUE, AQUA, ORANGE = "#2a78d6", "#1baf7a", "#e8833a"
SURFACE, INK, INK2, GRID, BUSY = "#fcfcfb", "#0b0b0b", "#52514e", "#e4e3de", "#f1efe9"
plt.rcParams.update({
    "figure.facecolor": SURFACE, "axes.facecolor": SURFACE, "savefig.facecolor": SURFACE,
    "font.size": 11, "axes.titlesize": 12, "axes.titleweight": "bold", "axes.edgecolor": GRID,
    "axes.labelcolor": INK, "text.color": INK, "xtick.color": INK2, "ytick.color": INK2,
    "axes.grid": True, "grid.color": GRID, "grid.linewidth": 0.8, "axes.axisbelow": True,
    "legend.frameon": False, "lines.linewidth": 2.2, "lines.markersize": 6,
    "axes.spines.top": False, "axes.spines.right": False,
})
DECAY = 0.6
NOISE = 0.03                       # noise floor sample, relative to one busy neighbour = 1
A_BUSY = range(0, 15)              # slot A: a neighbour uses it in cycles 0-14, then leaves
B_BUSY = range(15, 100)            # slot B: free, a new neighbour takes it from cycle 15
RESEL = 20                         # my reselection happens at cycle 20
CYCLES = list(range(0, 26))


def energy(busy, d):
    e, out = 0.0, []
    for c in CYCLES:
        e = e * d + (1.0 if c in busy else 0.0) + NOISE
        out.append(e)
    return out


fig = plt.figure(figsize=(16, 9))
gs = fig.add_gridspec(2, 3, height_ratios=[0.55, 1.6], hspace=0.3, wspace=0.28,
                      left=0.05, right=0.98, top=0.91, bottom=0.2)
fig.suptitle("SSA RSSI memory with decay: how a UAV decides which P1 slot is quiet", x=0.05, ha="left",
             fontsize=16, fontweight="bold")

# ---- top: what happens every cycle -------------------------------------------------------------
ax0 = fig.add_subplot(gs[0, :])
ax0.set_axis_off()
ax0.set_xlim(0, 100)
ax0.set_ylim(0, 10)
ax0.text(0, 9.6, "Every P1 cycle (19.8 ms), for every slot s the UAV is not transmitting in:", fontsize=12,
         color=INK2, va="top")
boxes = [
    (1, "1  Forget", f"E[s] ← {DECAY} × E[s]", "old history loses 40 % weight"),
    (35, "2  Listen", "E[s] ← E[s] + RSSI(s)", "energy heard in slot s this cycle"),
    (69, "3  Reselect (only when counter = 0)", "random pick among the\n25 % lowest-E[s] slots",
     "counter redrawn in 20-60 cycles"),
]
for x, head, body, sub in boxes:
    ax0.add_patch(FancyBboxPatch((x, 0.3), 30, 6.9, boxstyle="round,pad=0.02,rounding_size=0.8",
                                 fc="white", ec=BLUE, lw=1.6))
    ax0.text(x + 1.5, 6.4, head, fontsize=12.5, fontweight="bold", color=BLUE, va="top")
    ax0.text(x + 1.5, 3.7, body, fontsize=12.5, family="monospace", va="center")
    ax0.text(x + 1.5, 1.2, sub, fontsize=10.5, color=INK2, va="center")
for x in (31.3, 65.3):
    ax0.add_patch(FancyArrowPatch((x, 3.8), (x + 3.4, 3.8), arrowstyle="-|>", mutation_scale=18, color=INK2, lw=1.6))

# ---- bottom left: weight of an old sample ------------------------------------------------------
ax1 = fig.add_subplot(gs[1, 0])
ks = list(range(0, 13))
ax1.bar(ks, [DECAY ** k for k in ks], color=BLUE, width=0.7, label=f"decay {DECAY} (final): weight {DECAY}^k")
ax1.plot(ks, [1.0] * len(ks), color=ORANGE, ls="--", label="decay 1.0: weight stays 1\n(only halved at reselection)")
for k in (1, 3, 5):
    ax1.annotate(f"{DECAY ** k:.0%}", (k, DECAY ** k), xytext=(0, 5), textcoords="offset points", ha="center",
                 fontsize=10)
ax1.set_title("How much an old RSSI sample still counts", loc="left")
ax1.set_xlabel("sample age k (cycles ago)")
ax1.set_ylabel("weight in E[s]")
ax1.set_ylim(0, 1.25)
ax1.legend(loc="upper right", fontsize=9.5)
ax1.text(0.98, 0.52, "after 5 cycles (~0.1 s)\na sample counts < 8 %", transform=ax1.transAxes, ha="right",
         fontsize=10.5, color=BLUE)

# ---- bottom middle/right: two slots, decay 1.0 vs 0.6 ------------------------------------------
for col, d, name in ((1, 1.0, "decay 1.0 (no forgetting)"), (2, DECAY, f"decay {DECAY} (final)")):
    ax = fig.add_subplot(gs[1, col])
    ea, eb = energy(A_BUSY, d), energy(B_BUSY, d)
    ax.axvspan(-0.5, 14.5, ymin=0, ymax=1, color=BUSY, zorder=0)
    ax.plot(CYCLES, ea, color=AQUA, marker="o", label="slot A: neighbour LEFT at cycle 15")
    ax.plot(CYCLES, eb, color=ORANGE, marker="s", label="slot B: neighbour ARRIVED at cycle 15")
    ax.axvline(RESEL, color=INK, ls=":", lw=1.4)
    top = max(ea + eb) * 1.18
    ax.set_ylim(0, top)
    ax.text(RESEL - 0.3 if d >= 1.0 else RESEL + 0.3, top * 0.45, "my\nreselection", fontsize=10,
            ha="right" if d >= 1.0 else "left", va="center")
    ax.text(7, top * 0.97, "A busy, B free", fontsize=10, color=INK2, ha="center", va="top")
    ax.text(17.3, top * 0.97, "A free, B busy", fontsize=10, color=INK2, ha="center", va="top")
    a, b = ea[RESEL], eb[RESEL]
    good = a < b
    verdict = ("A looks quieter → picks A (correct)" if good
               else "B looks quieter → may pick B (wrong: B is busy now)")
    ax.set_title(name, loc="left")
    ax.text(0.0, -0.13, f"At cycle {RESEL}: E[A] = {a:.1f}, E[B] = {b:.1f}\n{verdict}", transform=ax.transAxes,
            fontsize=11, color=AQUA if good else "#c0392b", fontweight="bold", va="top")
    ax.set_xlabel("cycle")
    ax.set_ylabel("sensed energy E[s] (1 = one neighbour per cycle)")
    if col == 1:
        fig.legend(*ax.get_legend_handles_labels(), loc="lower center", ncol=2, fontsize=11,
                   bbox_to_anchor=(0.68, 0.005))

path = os.path.join(OUT, "decay_mechanism.png")
fig.savefig(path, dpi=150)
print(path)
