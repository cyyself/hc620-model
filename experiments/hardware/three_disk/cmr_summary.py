#!/usr/bin/env python3
import json, sys, statistics as st
D = sys.argv[1]
DISKS = ["sdf", "sdg", "sdh"]
TESTS = [("8g", "qd1"), ("8g", "qd32"), ("full", "qd1"), ("8g", "sync")]
for span, q in TESTS:
    print(f"\n== {span} {q}")
    for d in DISKS:
        iops, mean, p99 = [], [], []
        for r in range(3):
            try:
                j = json.load(open(f"{D}/r{r}_{span}_{q}_{d}.json"))["jobs"][0]["write"]
            except Exception:
                continue
            iops.append(j["iops"]); mean.append(j["clat_ns"]["mean"] / 1e6)
            p99.append(j["clat_ns"]["percentile"]["99.000000"] / 1e6)
        if not iops:
            print(f"  {d}: n/a"); continue
        print(f"  {d}: IOPS per round " + " ".join(f"{v:7.1f}" for v in iops)
              + f"  | avg {st.mean(iops):7.1f}  mean lat {st.mean(mean):6.2f} ms  p99 {st.mean(p99):7.2f} ms")
