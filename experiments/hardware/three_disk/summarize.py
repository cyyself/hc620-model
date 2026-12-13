#!/usr/bin/env python3
import json, glob, os, re, sys, statistics as st
D = sys.argv[1]
DISKS = ["sdf", "sdg", "sdh"]

def load(name, d):
    p = f"{D}/{name}_{d}.json"
    try:
        j = json.load(open(p))
    except Exception:
        return None
    return j["jobs"][0]

def bw(job, k):  # MB/s
    return job[k]["bw_bytes"] / 1e6

def lat(job, k):
    c = job[k]["clat_ns"]
    return c["mean"] / 1e3, c["percentile"].get("99.000000", 0) / 1e3

# A: sequential curve
zones = sorted({int(m.group(1)) for f in glob.glob(f"{D}/seqw_z*_sdf.json")
                for m in [re.search(r"seqw_z(\d+)_", f)]})
print("A. Sequential 1MiB QD4, per sampled zone (MB/s)   write: " + " ".join(f"{d:>6}" for d in DISKS)
      + "   | read: " + " ".join(f"{d:>6}" for d in DISKS))
rows = {d: {"w": [], "r": []} for d in DISKS}
for z in zones:
    w = [load(f"seqw_z{z}", d) for d in DISKS]
    r = [load(f"seqr_z{z}", d) for d in DISKS]
    wv = [bw(j, "write") if j else float("nan") for j in w]
    rv = [bw(j, "read") if j else float("nan") for j in r]
    for d, a, b in zip(DISKS, wv, rv):
        rows[d]["w"].append(a); rows[d]["r"].append(b)
    print(f"  zone {z:6d} ({z/52156*100:5.1f}%)            " + " ".join(f"{v:6.1f}" for v in wv)
          + "   |       " + " ".join(f"{v:6.1f}" for v in rv))
for k in "wr":
    print(f"  mean {'write' if k=='w' else 'read '}: " + "  ".join(
        f"{d}={st.mean(rows[d][k]):.1f}" for d in DISKS))
json.dump({"zones": zones, "rows": rows}, open(f"{D}/seq_curve.json", "w"))

def table(title, names, k, unit="iops"):
    print(f"\n{title}")
    for n in names:
        cells = []
        for d in DISKS:
            j = load(n, d)
            if not j:
                cells.append(f"{d}: n/a"); continue
            m, p99 = lat(j, k)
            if unit == "iops":
                cells.append(f"{d}: {j[k]['iops']:8.1f} IOPS  mean {m/1000:7.2f} ms  p99 {p99/1000:7.2f} ms")
            else:
                cells.append(f"{d}: {bw(j,k):6.1f} MB/s")
        print(f"  {n:20s} " + " | ".join(cells))

table("B. Full-stroke 4K random read", ["rr_full_qd1", "rr_full_qd32"], "read")
table("C. Conventional zones (first 8 GiB), 4K random",
      ["conv_randread_qd1", "conv_randread_qd32"], "read")
table("", ["conv_randwrite_qd1", "conv_randwrite_qd32"], "write")
table("C. Conventional zones sequential 1MiB", ["conv_seqw"], "write", "bw")
table("", ["conv_seqr"], "read", "bw")
table("D. All three concurrently, 4 GiB seq at mid-stroke", ["conc_write"], "write", "bw")
table("", ["conc_read"], "read", "bw")
