# Review rounds 1-5 (2026-12-12): hypotheses checked against code and device logs

Each round: the claim, the check (code path or measurement), the verdict, and what was done about it.
Companion notes: `npu-upscaler-plan.md` (FSR4 milestones and numbers), `fsr4-vulkan-shaders.md`,
`benchmarks.md`. The raw allocator analysis behind rounds 2-3 is the local `work/astra-allocator-entry.md`
(gitignored, working notes).

## Round 1 - FSR4 client/daemon arm mismatch can deadlock

Claim: the client picks its arm from the scaler output size, the daemon runs whatever `--arm` it was started
with, and neither side checked the other's tensor size; a mismatch parks both sides in `recv` forever.

Check: `bridge_send` (port) sent header + tensor unconditionally; `serve_tcp` (daemon) read the header and
then exactly its own arm's byte count. With differing arms the byte streams desync and both sides block in
`recv_all` with no timeout and no log.

Verdict: confirmed. Fixed and verified on the device:

- Daemon validates `req.width/height` against its arm, logs both sizes, replies status 12 and closes
  (`tools/npu_daemon/npu_daemon.cpp`, serve_tcp).
- 2 s SO_RCVTIMEO/SO_SNDTIMEO on both sockets; client validates reply `frame_id`.
- A round trip that fails after a confirmed stamp frees the slot instead of quarantining it, so the pipeline
  recovers when the right daemon returns. Only stamp timeouts (tensor possibly half-written) quarantine.
- Verified with a raw TCP probe (720p header against a 1080p daemon): clear mismatch log line, prompt reply,
  no hang. Commits `4a65f99`, `5a382c5`.

Resolution switching mid-session does not reinitialize the module (single init per process); `matches()`
routes non-matching requests to the seam fallback. The arm is picked from the scaler output size at first
FSR4 encode (1280x720 -> 720p arm, else 1080p arm).

## Round 2 - the memory reserve experiment targeted the wrong pools

Claim: at scene entry most new blocks are buffers, not images, and the earlier reserve/burst experiment did
not touch buffer pools at all.

Check (both hardware logs, M1 windows at scene entry):

| window | new blocks | = buf | = img | growth-lock waits |
|---|---|---|---|---|
| A1 (11.1 s) | 54 blocks / 1040 MiB | 43 / 688 MiB | 11 / 352 MiB | 45 (2684 ms total, max 229 ms) |
| B1 (10.0 s) | 53 blocks / 1024 MiB | 42 / 672 MiB | 11 / 352 MiB | 45 (2020 ms total, max 226 ms) |

(Block size 16 MiB buffers / 32 MiB images lets the split be derived from the totals: img = MiB/16 - blocks.)

Code check: the burst experiment applies only to `kOptimal` type 0
(`gpu_allocator.cpp`: `reserve_burst_ && p.kind == kOptimal && p.type == 0`, with the comment "Do not apply
to buffers"). Buffer low-water is 4 MiB of a 16 MiB block; image low-water is 8 MiB of 32 MiB.

Verdict: confirmed. The burst experiment could not have addressed ~80% of scene-entry growth because it never
touched buffer pools. The identical wait counts (45/45) also show burst on/off did not change the wait
behaviour in these windows. FPS is not comparable between A1/B1 as a policy effect (different thermals).

## Round 3 - expose the per-pool allocator counters that already exist

Hypotheses checked in `gpu_allocator.cpp`:

- "Reserve thread always waits 500 ms before refilling" - refuted: `allocate()` sets `wake` when free bytes
  drop below low-water and notifies the reserve thread immediately; the 500 ms tick is only the periodic path.
- "Queued frees explain entry delays" - unlikely for these windows: 6.6 ms (A1) and 7.9 ms (B1) of queued-free
  work in the window.
- "Block creation can block game threads" - confirmed by architecture: `make_block` runs under `grow_mtx` on
  the reserve thread (`tick`) and on the asking game thread (`allocate`); M9 in both logs shows individual
  block makes of 200+ ms. Which pool pays is not visible in the aggregated M1 line.

Action taken (measurement first, no watermark/reserve changes): `take_window()` now appends the per-pool
window counters it already collects - reserve blocks, game blocks + ms, retry fits, growth-lock waits + ms +
max - to each pool's segment of the M1 line, read before the reset. Totals are unchanged (sums still sum to
the M1 aggregates, max stays max). Commit `0bddf6c`. The next scene entry on device will show which pool's
waits dominate; only then is a per-pool refill change justified.

## Round 4 - Low Latency already exists; test it before building a queue mechanism

Code check: `low_latency::frame_start_delay` (`metal_runtime_submit_commit.inl`) sleeps the committing thread
so the next frame's first command buffer reaches the GPU ~3 ms before the GPU runs out of work; the delay is
learned per frame (queue behind previous frame -> grow; GPU idle between frame ends > 2 ms smoothed -> cut;
relearns after a 250 ms gap). Toggle: `set_low_latency` from the launcher switch (section "05 Latency and
power") or the in-game panel (`GameSettingsPanel`, takes effect immediately); persisted in LiveSettings.

v367 measurements with it OFF (from the round brief): heavy fragment commit->present avg 37.9 ms, waited for
previous frame avg 10.9 ms, GPU idle 1%; lighter fragment 17.8 / 1.7 ms, idle 5%.

Current state on device: the setting is ON (persisted). In light/menu windows the learned delay correctly
falls to 0 (GPU starving: idle between frame ends ~15.8 ms/frame, delay cut every frame), matching the
design. Heavy-scene ON numbers were not captured (log buffer rotated); the next heavy run produces them in
the same `Present` lines (commit->present avg, waited-for-previous avg, plus the low-latency block: delay
avg/max, queued-behind avg, idle frames).

Expectation setting (from the port's own UI text): when GPU-bound the mechanism costs ~6 fps; the gain is
control latency, not throughput. These numbers are commit->present, not input-to-screen.

FG interaction warning: FG snapshots (depth/motion) are paired to scaler encodes by index, while the FSR4
colour presented at encode N is the NPU result of an earlier frame (or a held repeat). Interpolating frame
N-1/N with N-1/N depth+motion therefore pairs colour of one age with vectors of another - ghosting risk.
FG on GPU is excluded by decision; revisit only with frame-id-tagged snapshots.

## Round 5 - FSR4 720p arm in the game: faster wrong, visually bad in motion

Measured (in-game benchmark, same build/settings except as noted):

| config | avg FPS | min | max |
|---|---|---|---|
| 1080p Quality (1280x720 in) + FSR4 1080p | 22.91 | 15.65 | 34.34 |
| 1080p Quality (1280x720 in) + TAAU | 22.80 | 13.93 | 37.73 |
| 1080p Performance (960x540 in) + FSR4 1080p | 33.06 | 22.98 | 53.87 |
| 720p Performance (640x360 in) + TAAU fallback* | 42.23 | 27.99 | 64.14 |
| 720p Performance (640x360 in) + FSR4 720p arm | 39.14 | 25.99 | 63.32 |

*The 720p TAAU run happened because the daemon was not up at the first encode and all slots quarantined.

Findings:

- The NPU does not cost fps: 1080p FSR4 vs TAAU at identical settings is parity (+0.5%), min fps better.
  The "halved fps" impression was comparing the benchmark average (~23) with menu/gameplay moments (35-60).
- Performance scaling is the big lever (+44% avg, +47% min going 720p->540p internal), slightly above the
  model predicted in the review (most frame time scales with internal pixels in the heavy scenes).
- The 720p FSR4 arm is both slower than TAAU at the same config (39.14 vs 42.23) and visually bad in motion:
  post applies stale model scalars (2-4 frames old) to the current mu-law frame, held repeats re-run post on
  the same tensor, and history feedback is disabled. Static frames look clean; motion swims.

Working recommendation: **1080p output + Performance scaling + FSR4 1080p arm** (33.06 avg, clean image) is
the current best configuration. Next quality work, in order: reprojection pass for `rpj` + MV calibration
(turn history feedback back on), then bridge stage overlap (transfer/execute) to cut parameter staleness.
FG on GPU is excluded by decision.
