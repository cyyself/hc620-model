# Model explainer

[`docs/explainer/index.html`](../../docs/explainer/index.html) is a single,
self-contained page that explains how `libhddsim` is built and how its timing
compares with the drives. Open it in a browser. Its data is embedded in the page;
the same data is also in `docs/explainer/data.json`.

## Where the numbers come from

- **Model side.** `model_probe.c` runs the real `libhddsim` on the full HC620
  layout (`hds_default_params(&p, 52156, 524)`) with the same access patterns as
  the hardware tests: sequential speed per zone, uncached seek pairs, full-stroke
  random reads at different queue depths, and 4 KiB CMR random writes (cached at
  QD1 and QD32, and flush after every write). It prints JSON to stdout.

  ```bash
  gcc -O2 -Ilibhddsim experiments/explainer/model_probe.c libhddsim/hddsim.c -lm -o build/model_probe
  ./build/model_probe        > results/explainer/model_out.json
  HP=1 ./build/model_probe   > results/explainer/model_out_hp.json   # head_profile=on
  ```

- **Hardware side.**
  - `results/explainer/three_disk_seq.json` comes from [`results/hardware/three_disk/`](../../results/hardware/three_disk/).
  - Seek pairs come from `results/hardware/hc620_uncached_seek.json`.
  - The 31 calibration zones come from `results/hardware/hc620_physics_results.json`.
- **Validation.**
  - `results/explainer/matrix_pairs.json` holds the model-vs-measured pairs from `hddsim_validate` (250 workloads).
  - `results/explainer/kvm_pairs.json` holds the 34 QEMU real-time pairs from `results/kvm/qemu_kvm_validation.json`.

## Main findings shown on the page

- **Sequential speed.** The default zoned-recording curve fits sdf, sdg and sdh within about 4% on average (R² 0.94–0.96).
- **`head_profile=on`.** It fits its 31 calibration zones at R² 0.999, but only 0.78–0.82 on the 24 new zones. It is overfit to those zones.
- **13 Dec 2026 recalibrations.** The model was refitted twice that day. The full before/after tables are in sections 7 and 8 of [`docs/hardware-findings.md`](../../docs/hardware-findings.md). In short:
  - Seek error falls from 1.07 to 0.66 ms RMS. The curve is now fitted together with a 0.46 ms read decode delay.
  - Full-stroke random reads are within 1% at QD1 and 2.5% at QD32 (230 vs 236 IOPS).
  - 4 KiB write + flush on CMR goes from +37% to 0%. From 4 dirty extents on, flushes use a journal commit.
  - Cached CMR random writes go from −18% to +5% over 8 GiB, and from −52% to −7% over all 131 GiB. The cache now holds 3,600 extents (66 MiB) and accepts one write per 0.45 ms.
  - The 250-cell matrix median error goes from 14.3% to 12.4% (log R² 0.954 → 0.970). SMR writes go from 34% to 21%, now that the validator emulates the kernel's zone write plugging.
- `results/explainer/model_out_before.json` is the same probe run against the model before both recalibrations, so the page can show both.
