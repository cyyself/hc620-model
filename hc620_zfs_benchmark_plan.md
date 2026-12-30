# HC620 benchmark handoff: whole disks vs. 64 GiB special slices

**Scope: design comparison only. This document is not permission to erase disks, change Proxmox, or migrate data.** The executing agent must complete Gate 0, present the planned commands and wait for explicit approval. Do not run the original execution plan. Prior inventory: [host review](hc620_zfs_review.md). Source workload evidence: [zdb output](data-1-zfs.txt).

## 1. Decision to make

Does routing metadata and small blocks around `dm-zoned` improve **sustained ingest and interactive latency during churn** enough to justify a second pool-critical vdev on the same spindles? Both designs use `dm-zoned` for bulk data. Neither tests raw ZFS on sequential-write-required zones.

| Arm | Per HC620 | Normal vdev | Special vdev | `special_small_blocks` |
|---|---|---|---|---|
| **A** (baseline) | Whole disk → one `dm-zoned` target; 524 conventional zones (131 GiB) before mapper overhead | 3-wide RAIDZ1 | None | Default 0 |
| **C32** (original idea) | First 256 zones → conventional slice; remaining 268 conventional (67 GiB) + all sequential zones → one `dm-zoned` target | Same 3-wide RAIDZ1 over translated tails | 3-wide RAIDZ1 over the three prefixes | 32K on test filesystem |
| **C0** (optional diagnostic) | Same split as C32, fresh pool | Same | Same | 0; metadata still prefers special |

**Why A might win:** out-of-order writes to different logical chunks can consume separate conventional buffer zones even for tiny writes. A gives the mapper 256 more zones per disk before overhead. C32 can trade reduced buffering for extra head movement between the front and the rest of each drive. A also has fewer mappings and only one ZFS leaf to replace per disk. None of this proves A is faster.

**Why C32 might win:** hot metadata and qualifying small blocks can bypass the mapper, avoiding some zone copying and competition for buffers. A small share of bytes can generate a large share of I/O. `32K` means block size after compression/encryption, not file size. C0 vs. C32 isolates the effect of small-data routing on the same split. A vs. C32 measures the whole design, not just one factor.

**Separate decision:** current `data-1` is RAIDZ2. Both main arms tolerate only one whole-disk loss. If two-disk tolerance is mandatory, do not recommend either for production. Benchmark a three-way mirror separately (Option B in the prior discussion); don't compare mirror vs. RAIDZ1 to explain the effect of splitting.

## 2. Gate 0 — read-only preflight and owner approval

Target is the owner's `pve` server, previously inspected at `10.12.2.3`. Recheck host identity and all inventory. Never target disks by `/dev/sdX`, position, size alone or glob. The only candidates are these **whole-disk** `/dev/disk/by-id/wwn-…` links:

| Slot | WWN | Serial | Last reported power-on hours |
|---|---|---|---:|
| 1 | `0x5000cca25bc551e5` | `VEGBPTMY` | 53,996 |
| 2 | `0x5000cca25bc9b3cf` | `VEGPANGY` | 52,323 |
| 3 | `0x5000cca25bc77b84` | `VEGJG8GY` | 4,700 |

1. Verify `uname -r`, `zfs version`, kernel config and `modinfo dm-zoned`, `dmzadm --version`, `lsblk`, `zpool status -P`, `dmsetup ls --tree`, mounts, swap, LVM/MD, holders, open handles, signatures (`wipefs -n`), PVE guest/storage assignments, and SMART (`smartctl -x`). Last inspection: OpenZFS 2.4.4, kernel 7.3.7-1-pve; module available, host `dmzadm` absent. No package install, module load or self-test at this gate.
2. **Known blocker:** stopped CT 100 has raw `dev0–2` passthroughs. All drives reported non-empty sequential zones. Ask what was written. The owner must confirm the contents are disposable and arrange exclusive host ownership, including removing/reassigning conflicting passthroughs and preventing restart with access. A stopped guest or blank signature scan is insufficient. Recheck after changes.
3. Match three distinct major:minor devices, WWNs and serials. Expect `HSH721414ALE6M0`, **14 TB**, `host-managed`, 27,344,764,928 × 512-byte sectors, 4 KiB physical. Parse every zone of each physical `blkzone report` with successful exit: 52,156 contiguous zones of length and capacity 524,288 sectors, first 524 conventional, then 51,632 sequential. No offline/read-only zones. First sequential sector 274,726,912. Stop on mismatch.
4. `data-0` was already DEGRADED. Flag it to the owner before scheduling load. Confirm backups, maintenance window, cooling, safety limits and stable guest workload. Recommend separately approved, passing extended SMART tests first (~28–29 hours each). Never use `data-0`, `data-1`, `zfs`, CT 102 or VM 104 for test data, staging or experiments. Do not touch their configuration, snapshots or mounts.
5. Return a dry-run inventory, exact WWN → mapping → vdev graph, test order, run/time budget, log destination and proposed setup/cleanup commands. **STOP** until the owner explicitly authorizes destruction of these three named disks, any host preparation, and the exact scope of repeated formats and scratch-pool destruction. Reconfirm anything outside that scope. If exclusivity, backups or service safety are in doubt, do not proceed.

## 3. Experimental controls and setup (only after approval)

- Run **A1 → C32-1** as a screening pair. If safe and authorized, run **C32-2 → A2** to reverse order. Each trial starts from fresh mapper metadata and a fresh pool, even adjacent C trials. Never convert a live A pool to C. If results disagree, report the spread and repeat a matched pair only with approval. Add C0 only if it would change the decision.
- Same disks in the same slot order, firmware, scheduler (`mq-deadline` already active), `dmzadm` version and reclaim reservation (e.g. `--seq=16` on each if supported), workload, seeds, pauses and host settings. Record starting temperatures, other host load, memory and ARC state. Avoid backup/scrub overlaps. Never drop host caches, change dirty-data/TXG/ARC tunables, issue forced reclaim, change udev/systemd, register test storage with PVE, reboot or inject failures.
- Use unique short trial/slot mapper labels, a unique disposable pool such as `hcbench_a1`, an empty private altroot and a bounded, owner-approved log location **outside** the scratch pool, preferably streamed off-host. Keep scripts and manifests off the scratch pool. Save the resolved WWNs, tables, labels and pool/leaf GUIDs off-host before testing.

### Build the requested arm

1. Before every destructive step, re-resolve the allowlist and check the expected dependency tree, current owners and previous trial teardown. For A use each whole by-id device as its own backend. For C, construct two `dm-linear` maps **per WWN** using these tables in 512-byte sectors; `BACKEND` denotes that verified by-id path, not a variable to copy blindly:

   ```text
   prefix: 0   134217728 linear BACKEND         0
   tail:   0 27210547200 linear BACKEND 134217728
   ```

   Verify `dmsetup table`, `deps`, sizes and offsets. Prefix must cover exactly zones 0–255, all conventional. It may report non-zoned on this kernel; a failed `blkzone` is not proof. Tail must expose 51,900 zones (268 conventional first), no overlap or gap. Stop if any check fails.
2. **Destructive:** format only the three approved A backends or C tails using the installed `dmzadm` syntax, with an explicit unique label per target. Start each on its own backend. Never combine drives behind a single mapper. Check the three final targets are non-zoned, 4096-byte logical sectors, correctly backed and healthy. Record actual capacities and initial `dmsetup status` counts. Never use a force flag, blanket wipe, raw `dd`, `blkdiscard` or zone reset to push through unexpected signatures. Stop and obtain a reviewed cleanup plan if prior trial metadata interferes.
3. Preview using `zpool create -n` on **final mapper paths only**, then create exactly the approved topology without `-f`. Use `-R <private-altroot> -m none` (temporary, `cachefile=none`), `ashift=12`, `autotrim=off`. Normal leaves are only the three `dm-zoned` outputs. Only C adds `special raidz1` over the three prefix maps. Never use the physical disk or untranslated tail as a ZFS leaf. No other vdevs.
4. Make one test filesystem `<pool>/work` with mountpoint `/work` under the altroot. Set `recordsize=1M`, `compression=lz4`, `atime=off`, `xattr=sa`, `dedup=off`, `sync=standard`, default caching, and the arm's threshold **before** file creation. Verify effective properties, `zpool status -P`, pool GUID, `zpool list -vp`, and mapper ancestry. Before each workload invocation verify `findmnt -M <altroot>/work` returns the exact ZFS source and mount, not a parent filesystem. Pin that directory with an open descriptor and use relative file operations underneath it; reject symlinks, mount crossings and unknown paths. Restrict deletions to manifest entries. Close descriptors before export.

## 4. Workload contract

Use a versioned local file harness, same code and seeds for every arm. No real user files, zvol, raw-device workloads, zero filling, sparse files or reflinks. This models the ~5 TiB file portion, **not** VM 104's 16 KiB volume. The small-file mix is a reproducible stress proxy, not an inferred exact file distribution.

**Implementation recipe:** zero-based IDs; generate deterministic incompressible bytes per `(seed=620, kind, file_id, generation, chunk_index)`; e.g. `hashlib.shake_128(f'620:{kind}:{i}:{gen}:{j}'.encode()).digest(n)` with 1 MiB bulk chunks and one chunk per small file. Record expected sizes and per-file SHA-256 while generating. Keep a manifest off-pool. Use one buffered sequential bulk writer, ordinary blocking file I/O, checking all return values, no per-block sync. Bounded parallel producers are fine; preflight generator + hashing to a discard sink without disk I/O. Require it to outrun the fastest measured storage path by at least 50%, otherwise fix the bottleneck and rerun both arms. Verify the bulk compression ratio is near 1.0.

Start collectors before writing. At each timed write phase measure from first operation through closing files and **`zpool sync <exact-test-pool>`**. Report application time and final sync time separately. Never call unqualified `sync` or `zpool sync`. Then observe **300 s fixed idle** with collectors running. Background reclaim can continue after ZFS sync. No extra tuning or waiting for a favorable zone count.

| Phase | Identical work in each trial | Record |
|---|---|---|
| 0. Smoke | Write, sync, read-verify and remove one 1 GiB probe plus 256 small files. Sync, check status and take the same idle interval. | Must pass before the large run. |
| 1. Bulk ingest | Create **128 × 8 GiB = 1 TiB** of generation-0 files sequentially. Keep them. Log cumulative completed bytes each second. | End-to-sync MiB/s, first 64 GiB vs. final 512 GiB rate (from completing file 63 through final sync), slowest rolling 60 s, stalls, zone pressure and drain. |
| 2. File tree | Create 1,024 directories × 256 files = 262,144 files. Size by `i % 4`: 4, 16, 32, 128 KiB respectively. Write temporary file, close, rename in directory; no per-file sync here. Total 11.25 GiB, including 3.25 GiB ≤32 KiB before overhead. | Files/s through sync, p99 creation latency, actual special allocation change. |
| 2a. Pre-churn check | Verify all small files and the 32 bulk files about to be replaced, in fixed ID order. Stop on mismatch. | Verification time separately; establishes the same preceding read workload. |
| 3. Mixed churn | 32 rounds, barrier at each round start/end. Worker 1 unlinks bulk ID `4*r` then writes its 8 GiB generation-1 replacement. Concurrent worker 2 atomically replaces small IDs `8192*r` through `8192*r+8191` in a fixed seeded shuffle. Same sizes, generation 1. For `i % 64 == 1`, time **write → fsync(temp) → rename → fsync(parent directory)**. Other files use Phase 2 semantics. No round-by-round pool sync. | 256 GiB bulk rewritten, 262,144 small replacements, 4,096 timed commits. Mixed elapsed time, bulk rate, commits p50/p95/p99/max, overlap and stall durations. |
| 4. Reassemble | After sync and idle, stop writers and pool/map collectors; export only the scratch pool. Stop each translation using its documented backend, then remove only trial linear maps. Recreate the identical graph and **start without formatting**. Import by recorded numeric GUID, `-N -R <altroot>` with repeated `-d <exact-final-device>`; mount only the test dataset. Recheck paths and resume collectors. | Timings, correct identities, no unexpected raw-disk discovery. If any step fails, preserve state and stop. |
| 5. Read and verify | In fixed seeded order stat all small files and read their first 4 KiB; repeat immediately. Then read and verify **every** expected file, size and digest against the final manifest, checking removals and unexpected files. Run `zpool scrub -w <test-pool>` and inspect final status and SMART. | First vs. warm scan (not a claim of cold hardware caches), read MiB/s, mismatches, scrub duration, repairs/errors. |

**Time budget:** ~1.27 TiB of application writes per trial, plus pre-churn reads, full verification and scrub. At 100 MiB/s the writes alone take ~3.7 hours, excluding sync stalls, metadata, reads and setup. This is not a speed prediction. Budget a maintenance window in hours per arm, potentially much longer. A short burst is not a substitute.

## 5. Evidence and stop rules

- Keep UTC timestamps plus a monotonic clock, phase markers, exact tool versions/commands and harness revision. Each second record application progress, per-operation timings or histograms, CPU, memory pressure, and physical per-disk counters/latency (`iostat -dx -y 1` or equivalent). Collect `zpool iostat -v -l -p -y -T u <pool> 1`. Every 5 s collect `dmsetup status <label>` for each target, preserving raw output. At phase boundaries save `zpool list -vp`, effective properties, `zpool status -P` and kernel warnings. Sample SMART temperatures periodically.
- For each disk plot free/total random zones and free sequential zones over time alongside application MiB/s. Report minimum free count and percentage, time below 50% and 10%, and recovery during idle. These counters are not bytes of user data cached. Large logical volume alone does not prove reclaim pressure. If neither arm shows meaningful pressure, **do not claim a reclaim advantage**.
- Compute host-to-disk write ratio = `512 × sum(delta sectors written on the three physical WWNs) / application payload bytes`, both to sync and including the fixed idle. Use field 7 of each resolved physical `/sys/class/block/<name>/stat`; reject counter resets. Do not add mapper counters to physical counters. This includes parity, metadata and reclaim; it is not internal media write amplification. Report special `ALLOC/SIZE` on the **top-level special vdev** over time. In C32 expect a material special allocation increase in Phase 2 (3.25 GiB eligible payload plus redundancy and metadata). If missing, investigate routing and effective properties before accepting the result. Do not infer block placement from IOPS alone.
- Count windows with no completed application I/O for ≥10 s while work is outstanding; record longest gap and longest individual sync. Do not hide stalled seconds. Use individual transaction durations for percentiles, not percentiles of one-second averages. Note CPU bottlenecks and unrelated host activity; repeat contaminated comparisons.
- **Stop issuing work** on an identity/mount change, failed command, I/O or checksum error, new SMART media error, pool degradation, controller reset, guest impact, owner time/thermal limit or 120 s without progress on a pending workload. Preserve logs; notify the owner. No forced removal, forced import, automatic repair, reboot or reformat on failure. Do not tear down maps while the pool is live or I/O is blocked.

## 6. Decision and handback

Agree limits **before** starting. Suggested defaults, not vendor specifications:

1. Reject any trial with failed integrity, reassembly, scrub repairs/errors or unacceptable service stalls. Investigate errors before further trials. If neither arm qualifies, recommend neither. Do not compare timings against a failed run. One run per arm is screening evidence only.
2. Choose **one primary metric before testing**: mixed p99 commit latency (default; 20% lower is material), mixed elapsed time (15% lower), or final-half ingest MiB/s (15% higher). Require the same material winner in both order-reversed pairs, no >10% regression on the other two metrics and no worse long stalls. Report absolute numbers and pairwise changes. A practical tie favors simpler A; conflicting results or tradeoffs go back to the owner. If C32 wins, test C0 to find out whether small-data routing adds value.
3. Before endorsing a winner for actual use, repeat at the projected working set (~5 TiB of synthetic file data, scaled tree and churn; separate approval). For C, check special allocation and growth margin against the configured reserve (new small-data placement stops at ~75% allocated by default; target <60% at expected working set). Do not extrapolate a 1 TiB run linearly or mistake this for a near-full-pool test. Where possible compare both finalists at the same scale.
4. Performance is **not** production approval. A real cold boot, one-drive loss/replacement, resilver under load, backup restore and migration need separate authorization and plans. For C a dead disk removes both a normal and a special leaf. Do not conduct fault injection on this shared host as part of this test.

Deliver a report with one row per trial, raw logs/graphs, per-phase numbers, failed runs, bottlenecks, and the exact state left on the host:

```text
trial | bulk sync MiB/s | last 512 GiB MiB/s | tree files/s | mixed s | commit p99/max ms | longest stall s | min free random % per disk | write ratio incl. idle | peak special % | scan 1/2 s | verify/scrub | reimport | pass?
```

Before another approved trial, confirm the scratch pool GUID, exact leaf graph and no users, then destroy **only that disposable pool** if authorized. After successful destruction, stop its three translations and remove only its own linear maps in reverse order. Never use global cleanup or force. At final handoff, absent explicit destruction approval, export the verified scratch pool and cleanly stop its maps, retaining the manifest and restart instructions. Do not restore raw guest access automatically. Recheck other pools and report any changes.

References: [Linux dm-zoned algorithm and status](https://docs.kernel.org/admin-guide/device-mapper/dm-zoned.html) · [WD dmzadm syntax](https://github.com/westerndigitalcorporation/dm-zoned-tools) · [ZFS allocation threshold](https://openzfs.github.io/openzfs-docs/man/v2.4/7/zfsprops.7.html#special_small_blocks) · [pool-scoped sync](https://openzfs.github.io/openzfs-docs/man/v2.4/8/zpool-sync.8.html) · [restricted import](https://openzfs.github.io/openzfs-docs/man/v2.4/8/zpool-import.8.html)
