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

## Rounds 6-15 (later same day): verification loop with Astra notes

Full records live next to Astra's notes as `work/astra-ember/NNN-result.md` (006-014). Headlines:

- **Storage (round 6-7, `007-result`)**: archive read/pread aggregates integrated (`CYP_FS`). Device data:
  24,576 reads / 2,950 MiB, avg 0.49 ms, p99 <10 ms, none >=50 ms - storage does not explain the
  100-300 ms scene-entry freezes. Thread closed unless aggregates change.
- **D4c CPU-count override (`009-result`, Astra `029`)**: the reported-core knob really resizes the
  game's worker pool (8 cores -> 7 redDispatchers, 6 -> 5) but bought no measurable heavy-scene gain
  (heavy means identical 45.6 vs 45.7 fps; overall avg +6% was light scenes/thermal noise, n=1).
  Heavy-window fps, not overall average, is the primary metric from here on.
- **Virtual gamepad + benchmark automation (`008-result`)**: `tools/vpad_inject.c` (uinput Xbox pad,
  legacy uinput_user_dev - UI_ABS_SETUP alone left hat axes at 0..0) and `tools/vpad.py`
  (press/seq/stick/bench). Proven flow: title Start (the ≡ prompt), intro skip B->Start->B, menu focus
  anchored on KONTYNUUJ by screenshot (focus persists and wraps), DOWN x3 to settings, RB x4 to Video,
  UP x6 to the benchmark button. Cold end-to-end verified repeatedly.
- **Post-lite + RCAS-direct (`010-result`)**: live post no longer writes the recurrent state (dead work
  under forced reset); RCAS-direct (writes the output image, skips present) is marker-gated - at 720p it
  measured within scatter (40.95 vs 41.55 avg), not promoted to default.
- **Main pair 018 (`018-result`, Astra `018`/`028`/`029`)**: ABBA TAAU vs FSR4 at 1920x1080/Performance.
  FSR4 is **-12% in heavy windows** (29.0 vs 33.2 fps, both pairs agree) - outside the noise bar.
  The 1080p arm's ceiling is transport: ~53 ms serial RTT (recv 29 ms of sender scheduling gaps +
  exec 13.5 ms + send 6 ms) caps new upscales at ~17/s with ~50% Held repeats. Recommendation reversed
  from round 5: at 1080p output prefer TAAU; the 720p FSR4 arm (11 MB/round trip) is the practical NPU
  configuration and measured at parity with TAAU earlier.
- **Bridge pipelining (`011-result`)**: daemon reader thread + split client worker made things *worse*
  (RTT 140 ms, Held 75%) - 37 MB in flight against 4 MiB socket buffers on a saturated device.
  Reverted; serial restored and re-verified. Affinity experiments (daemon/worker off CPU0) also did
  not move the recv stage.
- **Compact reply (`012-result`, Astra `013`)**: daemon sends channels 0-3 only (halves the reply);
  host pack/stride equivalence 0 mismatches; device A/B directionally positive (~3-5% RTT) but inside
  scatter at n=1 - stays marker-gated opt-in.
- **MV/gather (`013-result`, Astra `025`)**: host MV calibration mirror passes (8/8, ~0.000 px error
  both profiles given raw-in-content-UV). Device smoke test with gather enabled showed no catastrophic
  doubling/smearing (sign/scale not grossly wrong), but bench segments did not align for a paired
  verdict; axis-isolated pans are still owed. Gather stays off by default.
- **Blocker (rounds 15-16, `014-result`)**: the phone dropped off the network (host moved to
  192.168.2.0/24; no :5555 anywhere, old 192.168.1.13 unroutable). Axis pan test pending reconnect.
  Host checks (`probes/host_checks.sh`: governor, MV mirror, layout/pool, SPIR-V freshness, daemon
  syntax, matrix reader) all PASS on the current tree.

## Rounds 17-25: gather diagnosis closed, phase-A gates run

Full records in `work/astra-ember/015-result.md` to `023-result.md`. Headlines:

- **Axis pans executed (`015-result`)**: after reconnecting the phone (USB `tcpip` enable, Wi-Fi at
  192.168.2.233), scripted stick pans in free roam show the gather-off baseline clean and gather-on
  catastrophically speckled. Astra's host mirror then quantified the history-age skew (async ring
  posts sources behind; unscaled gather errs by `(age-1) x displacement`).
- **Age-scaled gather (`017-result`)**: tracking `hist_source_seq` and scaling displacement by
  history age improves silhouettes only marginally; fast pans still dissolve into full-frame speckle.
- **Sign/scale grid (`019-result`)**: gather multipliers +1, -1 and +0.5 all speckle on the bench
  flythrough - no scalar MV convention rescues the gather input.
- **Raw MV facts (`020-result`)**: an in-module stats reduction (over an earlier whole-texture copy
  attempt that faulted the GPU) shows the seam motion field is dense (99.6-100% nonzero), directional
  and UV-scaled plausibly (max |v| ~0.045/0.064 during the flythrough). Units/sign/pairing at the
  texture level are not the primary failure. During the first dump attempt the game SIGSEGV-crashed;
  the checker/copy path was replaced by the sampler-based stats shader.
- **Zero-displacement separation test (`021-result`)**: gather_scale=0 produces black frames, not
  merely ghosting. That separates the suspects: our `g.hist` content/domain (mu-law post output of
  reset-forced frames, rewritten by Held repeats) is incompatible with what the feature pass expects
  as history. Gather therefore stays OFF until an rpj reprojection pass writes correctly-aged,
  correctly-domained history (sequenced after the zero-copy transport work).
- **007 GPU stage timings (`022-result`)**: at 1080p, feature 0.58-0.84 ms, post 1.06-1.45 ms,
  rcas 0.71-1.25 ms, present 0.33-0.44 ms. present+rcas is 1.0-1.7 ms, below the ~3 ms gate in 043,
  so RCAS-direct does not get a 1080p pair (it remains marker-gated from the 720p measurement).
- **Phase-B device facts (`022-result`)**: `/dev/dma_heap/system` is openable and an 8 MiB
  FORMAT_BLOB AHardwareBuffer with GPU_DATA_BUFFER allocates/locks/writes from the shell domain;
  `/dev/dma_buf` is not openable. In-app Vulkan import, fence export and app-domain SELinux posture
  remain the real spike gates.
- **Daemon power profiles (`016-result` + addendum)**: eco doubles HTP execute time (~25 ms vs
  ~13 ms fixed) in every batch. Bench averages swung more with leg order/thermal state (25.06 hot
  first fixed leg, 32.17 eco, 30.18 fixed after cooldown) than with profile, so eco's supposed
  GPU-headroom benefit remains unproven; fixed stays default.
- **Low Latency clean pair (`023-result`)**: OFF avg 30.68 vs ON 29.27 fps; trimmed heavy windows
  31.00 vs 29.09 fps mean. In the same core windows ON cuts commit->present 48.74 -> 36.43 ms and
  previous-frame wait 16.54 -> 5.05 ms (weighted). The mechanism works as documented - roughly
  2 fps of heavy-scene throughput for ~12 ms of latency - and the persisted ON setting was restored.
- **Buffer-burst A/B at scene entry (`024-result`, 043 run 2)**: three cold entries (none /
  image-burst / image+buffer-burst) over the first 100 s of M1 windows. Lock-wait counts drift down
  (79 -> 74 -> 63) and peak blocks are unchanged (~2.29 GiB), but total wait does not clear the bar
  and the worst single wait grows (375 -> 611 -> 1820 ms), so burst refill stays OFF. The M1 line
  also truncates in the 2048-byte logger buffer before the img-pool segment - header totals were
  used; buf0 (buffer pool) is where the waits sit.
- **Eco on the 720p arm (`027-result`, 047 queue)**: exec penalty +45% (6.1 -> 8.6-9.3 ms) vs +90% at
  1080p; bench avg nominally higher again (37.41 -> 38.68) but inside the ±20% thermal/order swing
  established in 016. Eco remains unproven on both arms; fixed stays default. Device restored to
  1080p render + fixed-profile 1080p daemon after the pair.

## Rounds 26-39: zero-copy shapes closed, session forensics, recovery verified

Full records in `work/astra-ember/024-result.md` to `039-result.md`. Headlines:

- **Zero-copy gate chain closed with evidence**: shell-domain IPC mechanics PASS (`025`: socketpair +
  SCM_RIGHTS + AHB slots + eventfd, kick->done 198 us avg); app->shell abstract unix denied errno 13
  (`026`); shell->app abstract connect never succeeds in a full 60 s window (`028`); app-domain QNN
  fails at deviceCreate rc=0x36b1 despite dlopen/providers/backend succeeding (`032`); qnnMemRegister
  rejects memfd and regular files rc=0x1f43, accepts only true dma-buf (`033`).
- **File-mediated doorbell measured at parity (`035`)**: daemon `--file-serve` + module file transport
  works end-to-end (cross-domain mmap coherency proven in `034`) but RTT 33-35 ms matches TCP -
  FUSE staging costs eat the socket savings. TCP bridge remains production; all three zero-copy
  shapes are now closed (`030` plan records the decision tree).
- **Player session forensics (`029` + addenda)**: a live evening session captured passively showed
  three stall classes - backgrounding transitions (SmartPower-stamped), thermal feed starvation in
  5000-7000-draw scenes (zones pinned at the 95 C trip), and shader-compile bursts (29 s compile +
  27 s AIR->SPIR-V over ~44 min; worst single window 9876 ms). Heavy-window fps decayed 42.3 -> 40.1
  -> ~27-30 across the evening; 19/51 heavy windows below 30 fps in the first snapshot.
- **Latent mvstats bind bug**: since round 22 the mvstats diagnostics block stole the pipeline bind
  before the feature dispatch under gather, so slot.in was never written (black frames). Fixed with
  an explicit rebind; gather-only renders speckled-but-visible again. Found during rpj bring-up (`037`).
- **rpj reprojection wired (`037`)**: MV ring + per-slot history snapshot + backward-warp reproject
  feeding the feature gather with identity MV, marker-gated. Live on device: renders correctly,
  grain comparable to plain gather in stills, ~5-8% new/s cost. Temporal-diff measurement was
  confounded by screencap-induced quarantine in one run (`038`) and showed no clear rpj advantage
  in the clean retry; rpj stays opt-in pending a proper temporal-diff protocol.
- **Slot quarantine recovery verified (`039`, closes `029`)**: a marker-gated stamp-deadline scale
  (`cyport_fsr4_stamp_scale`, re-read per job) reproduces the 029 ring death on demand (all slots
  Dead, new/s 0, age 36-46 s); restoring the scale recovers slots in-process via trial jobs
  ("slot N recovered from quarantine", new/s back to 23-26) with no game restart.
- **Thermal gate for background compiles (`036`)**: low-priority PSO compiles wait while the hottest
  thermal zone is >= 92 C (1 s cached check); high jobs always run. Cool-device sanity verified;
  hot-trigger verification owed in a long session.
- **Governor ladder (`a881276`)**: thermal governor now walks FSR4 -> TAAU -> SGSR2 one step per
  decision (same samples/cooldown discipline) instead of jumping straight to the cheapest path;
  host test 16/16 PASS. Device verification under heat with `CYPORT_THERMAL_GOV=1` still owed.
- **Logger/M1**: line buffer raised 2048->4096 (`844d25b`), then the M1 line split into a
  "pools cont" second line because logd caps payloads at ~1024 B regardless (`b436806`).
- **Daemon ops lesson**: restart the daemon between sessions (sleep >= 3 s after pkill; immediate
  restart fails dlopen/fights HTP teardown, and a wedged accept backlog spins connects at EINPROGRESS).

## Rounds 40-41: governor upgrade made reachable; temporal table closed

Full records in `work/astra-ember/036-result.md` (addenda), `038-result.md`, `040-result.md`,
`041-result.md`. Headlines:

- **Governor upgrade leg was dead code in every rendering state** (`040`): after a heat soak the ADPF
  headroom stays >= 0.75 through minutes of title/pause rendering, so the headroom-gated upgrade
  never fired on device (tested three ways). Fixed by keying the upgrade on frame time alone:
  60 consecutive fast, non-stuttering samples earn one ladder step, evaluated independently of the
  hot branch (never on a sample that just downgraded). A 180 s downgrade-quiet period bounds the
  resulting limit cycle at light load while soaked (observed ~200 s period on device, vs ~40 s
  unbounded). Host test 16/16 with the new semantics; downgrade ladder device-verified three times.
- **Temporal stability, sparse health-gated protocol (`041`, supersedes `038` dense numbers)**:
  idle MAD - reset 9.55, gather 9.08, rpj 7.16; slow-pan residual - gather 6.79 < rpj 9.22 (median)
  < reset 14.87. The 015 gather catastrophe does not reproduce at slow pans with a healthy worker;
  rpj shows no resolved advantage over plain gather (within inter-run noise) at ~5-8% new/s cost,
  so it stays opt-in. Dense-capture measurements are confounded (screencap stalls quarantine the
  ring on a hot device - itself a finding).
- **Thermal gate for background compiles (`036` addenda)**: trip-point zones (`cpu-hw-trip-*`)
  report a constant 95000 even cold - the gate now skips them (first version would have throttled
  forever). Positive engagement still unobserved: it needs low-priority jobs flowing while real
  zones are >= 92 C, which a warm pipeline cache + steady play never produces (bench loop peaks at
  79 C; UI preset-cycling cools below the gate before a toggle lands). Armed and logged for the
  natural occurrence.

## Rounds 62-64: daemon wedge hardened; sustained pair complete

Full records in `work/astra-ember/062-result.md` to `064-result.md`. Headlines:

- **Daemon wedge (`062`)**: the 30-min sustained run died at ~12 min - one graphExecute stall queued every
  handler behind the serial accept/execute path (connects succeed at kernel level, zero round trips
  complete, silently stale Held imagery at healthy fps). Hardened: thread-per-client handlers, listen
  backlog 1 -> 16, execute serialized by mutex, and a watchdog that exits after 30 s without a successful
  execute (wrapper restarts it in 2 s; the module reconnects automatically). Verified by hot-swapping the
  daemon under a live game and by a freeze elicitation.
- **Sustained pair (`063`, `064`)**: 34-min wander at 94-96 C zones, both legs flat (no thermal decay,
  zero heavy windows < 30 fps of 395): FSR4-720 mean ~37.9 heavy fps, TAAU control ~43.3 (+14%),
  same direction as the 018 ABBA. The watchdog fired once during the FSR4 leg and self-healed
  transparently - the 062 failure mode is contained. FSR4 cost is a steady tax, not a thermal cliff.
- **Astra queue disposition (`061`)**: notes 042-060 fully mapped - implemented+verified (039/040/041
  line), measured-closed (zero-copy chain, eco, burst), or assessed-deferred with reasons (057 axes 2+
  blocked on hooks, 059 JNI gap, 055 remaining scenes belong to live player sessions).
