#!/usr/bin/env python3
"""Rebuild docs/explainer/data.json and the data embedded in docs/explainer/index.html.

Inputs: results/explainer/*.json (model probe output, three-drive sequential table),
results/hardware/*.json, results/calibration/hddsim_offline_validation.json and
results/kvm/qemu_kvm_validation.json. Run from anywhere after regenerating those.
"""
import json
import pathlib
import re

ROOT = pathlib.Path(__file__).resolve().parents[2]
R = ROOT / "results"
E = R / "explainer"


def load(p):
    return json.loads(pathlib.Path(p).read_text())


def matrix_pairs():
    h = load(R / "hardware/hc620_heavy_results.json")
    v = load(R / "calibration/hddsim_offline_validation.json")
    out = []
    for reg, hk in (("pmr", "pmr_matrix"), ("smr", "smr_zbd_matrix")):
        hw = {(c["read_ratio"], c["bs"], c["qd"]): c for c in h[hk]}
        for c in v[reg + "_matrix"]:
            k = (c["read_ratio"], c["bs"], c["qd"])
            m = hw[k]
            out.append([reg, *k, round(m["read"]["bw_mib_s"] + m["write"]["bw_mib_s"], 3), c["total_bw_mib_s"]])
    return out


def kvm_pairs():
    h = load(R / "hardware/hc620_heavy_results.json")
    k = load(R / "kvm/qemu_kvm_validation.json")
    out = []
    for reg, hk in (("pmr", "pmr_matrix"), ("smr", "smr_zbd_matrix")):
        hw = {(c["read_ratio"], c["bs"], c["qd"]): c for c in h[hk]}
        for c in k["realtime"][reg + "_cells"]:
            key = (c["read_ratio"], c["bs"], c["qd"])
            m = hw[key]
            f = next(x for x in k["fast_ram"][reg + "_cells"] if (x["read_ratio"], x["bs"], x["qd"]) == key)
            out.append([reg, *key, round(m["read"]["bw_mib_s"] + m["write"]["bw_mib_s"], 3), c["bw_mib_s"],
                        f["bw_mib_s"], f["speedup_x"], f["hw_elapsed_ms"], f["wall_ms"]])
    return out


def main():
    m = load(E / "model_out.json")
    mb = load(E / "model_out_before.json")
    t = load(E / "three_disk_seq.json")
    phys = load(R / "hardware/hc620_physics_results.json")
    unc = load(R / "hardware/hc620_uncached_seek.json")["uncached_read_seeks"]
    mp, kv = matrix_pairs(), kvm_pairs()
    (E / "matrix_pairs.json").write_text(json.dumps(mp))
    (E / "kvm_pairs.json").write_text(json.dumps(kv))

    r1 = lambda x: round(x, 1)
    r2 = lambda x: round(x, 2)
    D = {}
    D["seqDef"] = [[z, r1(r)] for z, r, w in m["seq"]["default"]]
    D["seqHp"] = [[z, r1(r)] for z, r, w in m["seq"]["head_profile"]]
    D["z24"] = t["zones"]
    D["disks"] = {d: [r1(x / 1.048576) for x in t["rows"][d]["r"]] for d in ("sdf", "sdg", "sdh")}
    D["sdc"] = [[r["zone"], r1(r["read_mib_s"])] for r in phys["radial_zbr"]]
    ms = {(r["za"], r["zb"]): r for r in m["seek"]}
    D["seek"] = [[u["type"], u["za"], u["zb"], r2(u["mean_us"] / 1000), r2(ms[(u["za"], u["zb"])]["mean_ms"]),
                  r2(ms[(u["za"], u["zb"])]["parts"]["seek_ms"]), r2(ms[(u["za"], u["zb"])]["parts"]["rot_ms"])]
                 for u in unc]
    D["qd"] = [[r["qd"], r1(r["iops"]), r2(r["parts"]["seek_ms"]), r2(r["parts"]["rot_ms"])] for r in m["qd"]]
    old = {r["mode"]: r["iops"] for r in mb["cmr_rw"]}
    D["cmr"] = {r["mode"]: [r1(r["iops"]), r1(old[r["mode"]])] for r in m["cmr_rw"]}
    D["mat"] = mp
    D["kvm"] = [[k[0], k[1], k[2], k[3], k[4], k[5], k[6], k[8], k[9]] for k in kv]
    s = json.dumps(D, separators=(",", ":"))
    (ROOT / "docs/explainer/data.json").write_text(s)

    page = ROOT / "docs/explainer/index.html"
    html = page.read_text()
    html, n = re.subn(r"const D=\{.*?\};\n", lambda _: "const D=" + s + ";\n", html, count=1, flags=re.S)
    assert n == 1, "embedded data block not found"
    page.write_text(html)
    print(f"data.json: {len(s)} bytes; page updated")


if __name__ == "__main__":
    main()
