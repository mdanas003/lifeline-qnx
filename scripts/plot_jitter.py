#!/usr/bin/env python3
"""Plot wake-up latency histograms written by jitterbench -o.

    python3 scripts/plot_jitter.py qnx.csv linux.csv [-o docs/jitter.png]
"""
import argparse
import matplotlib.pyplot as plt


def load(path):
    osname, xs, ys = "?", [], []
    with open(path) as f:
        for line in f:
            a, b = line.strip().split(",", 1)
            if a == "os":
                osname = b
            elif a.isdigit():
                xs.append(int(a))
                ys.append(int(b))
    return osname, xs, ys


ap = argparse.ArgumentParser()
ap.add_argument("files", nargs="+")
ap.add_argument("-o", default="docs/jitter.png")
args = ap.parse_args()

fig, ax = plt.subplots(figsize=(8, 4))
for p in args.files:
    name, xs, ys = load(p)
    total = sum(ys)
    ax.step(xs, ys, where="post", label=f"{name} (n={total}, max {max(xs)} us)")
ax.set_yscale("log")
ax.set_xlabel("wake-up latency (us, 1 us bins)")
ax.set_ylabel("count (log)")
ax.set_title("1 kHz periodic task under full CPU load")
ax.legend()
fig.tight_layout()
fig.savefig(args.o, dpi=150)
print("wrote", args.o)
