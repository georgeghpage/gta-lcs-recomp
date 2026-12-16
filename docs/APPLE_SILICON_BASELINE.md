# M2 performance baseline

15 December 2026 · Phase 0 · [Architecture and recommendations](APPLE_SILICON_AUDIT.md)

**The clearest lead is internal resolution with multisampling.** The 1440p output test sustained its 60 cap over seconds 10–30 at original internal scale. The matched-resolution test averaged 15.1 game FPS. The main thread often spent much of a slow frame waiting or descheduled. The GPU execution time and the source of that wait are unresolved. These are configuration observations on the same executable. No optimization or before/after speedup is claimed.

## Conditions

The existing local v0.1.7 build and generated-input stamp both point to 271eb79. ARM64 Release, ThinLTO, Apple M2, Darwin 24.6.0, native Metal. Each run used the configured USA 1.01 disc, its own empty data directory, hidden offscreen rendering, no physical input, skipped logo movies, audio enabled, original 4:3 aspect and independent timing. No live save or user settings were changed. The scenarios cover the opening sequence, without input or a matched PCSX2 capture.

The user reported laptop temperature spikes. Testing stopped. **Use saved data only on this laptop.** No temperatures, thermal state, clocks, power or fan telemetry were recorded. The effects of thermal throttling, shader cache state and run order cannot be separated. A hidden run can exercise the GPU heavily. It cannot measure actual display pacing.

| Recording | Time limit | Cap | Output | Internal setting | MSAA | Additional diagnostics |
|---|---:|---:|---|---|---|---|
| base | 65 s | 60 | 1280×720 | 1× | off | upload accounting |
| gsprof | 38 s | 120 | 1280×720 | 1× | off | GS thread sampling, worker and stream logs |
| high | 72 s | 60 | 2560×1440 | 1× | 4× | worker, stream, host spikes over 20 ms |
| native | 37 s | 60 | 2560×1440 | match 2560×1440 | 4× | same as high plus target dimensions |

For provenance, the common settings were `VCS_TIMING=1`, `VCS_FPS` as listed, `VCS_KEEP_SETTINGS=1`, `VCS_DATA_DIR` per run, `PS2X_HIDDEN_WINDOW` as listed, `PS2X_PERF_LOG`, `PS2X_RHI_STATS=1`, `PS2X_HLE_STATS=1` and `PS2X_AUDIO_STATS=1`. The base used `PS2X_HW_UPSTATS=1`. The sampled run used `VCS_PROFILE=5` and `VCS_PROFILE_THREAD=GsStage`. The last three used `PS2X_RENDER_THREAD_LOG=1` and `VCS_STREAM_LOG=1`. Both 1440p runs used `PS2X_HW_OUTPUT=2560x1440`, `PS2X_HW_MSAA=4` and `PS2X_HOST_SPIKES=20`. Only native used `PS2X_HW_SCALE=0`, `PS2X_HW_FRAME=2560x1440` and `PS2X_HW_RT_LOG=1`. Output size alone does not set the internal resolution.

## Common elapsed-time window

One run per configuration, inclusive CSV timestamps 10–30 s. FPS equals 1,000 times the row count divided by summed frame milliseconds. Percentiles follow `tools/perf_report.py` (nearest index on the sorted samples, half up). Rows describe game frame marks, with a VBlank fallback during long gaps. The game clock can diverge under load. Equal wall time does not establish equal camera, gameplay or draw sequence.

| Recording | Rows | FPS | p50 ms | p95 ms | p99 ms | Max ms | Audio underruns |
|---|---:|---:|---:|---:|---:|---:|---:|
| base | 1,186 | 59.29 | 16.667 | 16.701 | 16.950 | 129.059 | 1 |
| gsprof | 2,399 | 119.95 | 8.333 | 8.351 | 8.365 | 12.614 | 0 |
| high | 1,200 | 60.00 | 16.667 | 16.693 | 16.726 | 17.225 | 0 |
| native | 303 | 15.10 | 41.333 | 214.025 | 302.424 | 381.623 | 2 |

Per game sample, means. Game is the residual after the runtime's timed phases. Render is game-thread submission **including waits**. The worker and GS run concurrently. Do not add their times to the game phases.

| Recording | Game ms | Render ms | IOP ms | Wait ms | GS draws | Texture creates | Decode µs | GS VU1 count |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| base | 3.351 | 1.130 | 0.107 | 12.276 | 1,456 | 0.333 | 13.678 | 3.53 |
| gsprof | 2.417 | 0.843 | 0.059 | 5.019 | 1,473 | 0.209 | 6.061 | 11.20 |
| high | 3.325 | 12.782 | 0.118 | 0.442 | 1,462 | 0.332 | 17.064 | 7.54 |
| native | 4.026 | 45.063 | 0.415 | 16.700 | 1,481 | 0.983 | 62.152 | 5.79 |

### Including startup, outliers and the end of each saved CSV

| Recording | Last complete timestamp | Rows | FPS | p99 ms | Max ms | Underruns |
|---|---:|---:|---:|---:|---:|---:|
| base | 61.310 | 2,972 | 48.48 | 34.766 | 1,063.455 | 2 |
| gsprof | 30.559 | 3,432 | 112.31 | 16.351 | 473.749 | 1 |
| high | 70.213 | 4,099 | 58.38 | 16.876 | 413.690 | 3 |
| native | 35.401 | 624 | 17.63 | 297.682 | 971.719 | 5 |

The runner stopped at its time limits (124). Buffered tail samples can be lost. No run establishes long-session stability. Logging and sampling overhead differ.

- **Base failure.** Seconds 20–45 averaged 60 FPS, p99 16.773 ms. Near second 50 host presentation stopped advancing. At 56 and 61 seconds the summaries reported 0 host FPS and about 1.6 game FPS. Audio played zero frames in those intervals, hit 400 ms queued and dropped samples. Underrun counts alone miss this. The longer high run crossed 50 s with shorter event/tick spikes and later a 414 ms outlier, then recovered. No evidence identifies a deadlock, sleep, thermal mechanism or driver fault. Keep the failure open.
- **Resolution and waits.** Early 3D windows showed roughly 18 Metal passes with one suspension in base, around 20 and six in high. The high run had about 690–700 ms/s of render-worker post waits in several intervals while holding 60 FPS. Native logged a 60.8 ms host spike with 1.9 ms thread CPU, 60.7 ms in frame handling. This supports backpressure or descheduling. The spike logger cannot distinguish frame semaphore, synchronization, scheduling or GPU execution. No basis for moving the bottleneck to simulation.
- **Target extent.** All seven native target reports show FBP 0 at guest 640×1472, actual 2560×4731 and four samples. RGBA8 color payload is 2560 × 4731 × 4 bytes × 4 samples = 184.8 MiB. A full single-sample resolve would add 46.2 MiB if allocated. FBP 140 and 280 also appeared at 2560×1646. These are nominal sizes, excluding tiling, compression, spare textures, depth and other resources. They are neither measured RSS nor measured bandwidth.
- **CPU.** A 7,660-sample GS interval in gsprof reported 51.3% condition-variable wait, 6.3% `UploadImage`, 4.0% `hashBytes`. These are sampled PCs including idle time. ThinLTO inlining limits attribution. A different interval showed 1.0% in `tiny_malloc_from_free_list`. A wait sample alone cannot establish lock contention.
- **Texture traffic.** One base upload report recorded 1,464,269 whole transfers, 736,602 skipped. A nearby lazy-queue report showed 727,418 deferred and 722,534 made obsolete. Of 161,678 texture lookups, 161,628 hit. These independent log windows are approximate. Even skipped transfers currently pay the full hash. CSV `tex_uploads` counts texture creation records, not IMAGE transfers. Metal KB includes buffer updates. Over 3,200 GS draws per game frame appeared late in high, while the RHI logged roughly 3,900 draws per host frame. Extra passes, UI and different frame boundaries prevent a one-to-one comparison.
- **Shaders and downloads from disc.** The older Metal counter combined library compilation and pipeline creation. Its last printed totals were 268 / 93 / 583 / 873 ms in run order. The logs cannot identify the compilation phase of an individual hitch. One gsprof streaming report counted 129 reads, 13.4 MB, 403.8 ms reading. It measures service time across requests, without queue age or conversion latency.
- **Unmeasured.** `gl_ms` is host wall time around `UploadFrame`. It is not GPU time. Worker/GS busy times are maintained internally but omitted from these CSVs. No per-asset latency distribution, GPU timestamps, process memory series, PCSX2 reference, Xcode Instruments trace, Metal HUD or frame capture was collected. Only Command Line Tools were found, with no `xctrace`. No cross-platform, multi-generation, save or mission validation was performed.

## Offline review

Raw files stay in ignored `build/phase0/<recording>.csv` and `build/run/phase0-<recording>.log`. The tables above survive build directory cleanup. The existing report reads a single CSV without launching the game.

```sh
python3 tools/perf_report.py build/phase0/base.csv --from 10 --to 30
python3 tools/metal_report.py build/phase0/native.csv --log build/run/phase0-native.log --from 10 --to 30
python3 tools/test_metal_report.py
```

`metal_report.py` prints JSON. `csv_window` describes the selected game samples. `whole_log_only` sums printed transfers, lookups and audio drops, takes the maximum of cumulative compilation times and reports the largest observed RGBA8 payload per framebuffer base. An isolated zero host FPS sample is normal if a game interval contains no host tick. Consecutive zero samples in base covered 11.31 seconds.

### Opt-in Metal summary

`PS2X_METAL_SUMMARY=1` logs the GS scale, native-frame mode, requested MSAA, configured filtering and
trails setting at renderer creation. It reports the actual drawable dimensions, VSync and observed
Metal attachment sample counts on the first present and then about every five seconds. If the
window has no drawable, its dimensions are unavailable. The sample counts cover render encoders
opened since the prior sample, including single-sample passes. Anisotropy applies only to eligible
game textures with mips. Keep settings fixed during each comparison.

Pass the matching CSV and log to `tools/metal_report.py --log … --from … --to …`.
`metal_summary.window` uses the same monotonic clock origin as the CSV. CPU seconds per wall
second use two adjacent samples inside the chosen window. Values above one represent work
across multiple threads. Thermal transitions and allocated-byte peaks are limited to sampled
moments. A hung host stops emitting summaries. Metal allocation bytes and the recommended
working-set size describe the selected device. The recommendation is a performance threshold.
Thermal state describes system pressure. New samples also include the system's Low Power Mode flag
and the applied thermal policy. Temperature, energy and clock throttling need
independent measurements.

Use the summary for the first paired comparisons on an authorized host. Start at 2×, 60 FPS and
one sample, then compare `LCS_PS2_BLUR=0` alone if a clearer image is desired. The switch skips the
warped blend while retaining tint and the separate motion history. Try `PS2X_HW_ANISO=2` separately.
Consider 3× only after representative sustained 2× play passes the pacing, audio and thermal checks.
Use `PS2X_AUDIO_STATS=1` on both sides to check drops. Use the verbose trace separately for GPU
timing and its coverage. Host timing and CPU workload can guide follow-up measurements.
Keep the paired log before another launcher run replaces it. Unset diagnostics after capture.

### Opt-in Metal frame trace

`PS2X_METAL_TRACE=1` adds `[metal-trace]` lines to the game log. Leave it unset for normal play.
Each host frame reports CPU wall time for semaphore and command-buffer acquisition, drawable acquisition,
readback waits, submission, shader libraries and pipeline misses. It also reports operation counts and effective
attachment sample counts. Setup work before the first present can appear in the first frame. The stall report
names the last entered and completed host stages and can trigger while the game thread still advances.

Command-buffer rows carry a host frame ID and within-frame ordinal. Readback splits and final submissions use
the same IDs. GPU timestamps come from completion handlers. A bounded mailbox passes them to the host log
writer. The report distinguishes dropped records, buffer failures, missing timestamps, offscreen work, frames
without a drawable and partial traces. GPU sum and span percentiles include only frames with valid timestamps
for all buffers. The sum describes command-buffer intervals and the span includes gaps between them.

The frame line also gives the stage that first waited for the two-frame semaphore and the number of
actual Metal draw calls, including additional passes and the window composition. Onscreen drawable
callbacks carry the same frame ID and raw presentation time. The report distinguishes zero times,
invalid times, missing callbacks, queue overflow, unavailable drawables and offscreen work. A repeat
means consecutive successful callbacks used the same GS composition or movie upload. Overlays can
change independently. Intervals come from successive successful callbacks and include gaps in
coverage. [Apple's drawable timestamps](https://developer.apple.com/documentation/metal/mtldrawable/presentedtime)

Pass the paired game CSV and log to `metal_report.py`. Its trace window selects host starts using the same
monotonic epoch as the game CSV. Its integrity counts describe the whole trace, including completions without
a frame record. Host intervals and game samples have different boundaries. `gl_ms` measures CPU wall time
around `UploadFrame`. EE, worker, queue and GS timings overlap.

### Target extent trace

`PS2X_HW_TARGET_TRACE=1` reports Metal target extent changes in five-second intervals. For each framebuffer
base it records the first and last extent transitions and the last effective request, growth counts by source, and cases
where the remembered dropped size increased a request. A draw's scissor, clear's scissor, upload, post-effect
write-back, native copy or pre-existing depth size can supply the request. Depth keys encode the Z base and
the existing frame-scale and multisample groups.

Row ends are exclusive guest coordinates. Writes are upper bounds from scissor and transfer extents. Explicit
copy, display and preservation readers have conservative bounds. Shader sampling with unknown coverage is
counted separately. A known read after a write records a possible read extent, independent of the full
physical surface touched by a resolve. These counters cannot establish pixel liveness.

The pool lines estimate the nominal live GS color, depth, resolve and spare payloads from physical dimensions
and actual Metal sample counts. They count allocations, spare reuse and count-limit evictions. They omit
auxiliary effects, compression, allocation overhead and resources retained by in-flight command buffers. The
saved recordings contain no spare snapshots. The eight-entry policy stays in use pending evidence of unused
oversized spares and measured allocation churn.

The effect lines count the largest history copy dimensions, copied RGBA8 payload per interval,
retained history and trails surfaces, and the nominal trails write-back and single-sample display-copy
payloads. The report divides totals by printed interval time. Copy bytes count the region once.
These are payload estimates without compression, reads and writes on the bus, or measured bandwidth.
With `PS2X_RHI_STATS=1`, the ring lines show total chunk lengths, oversized chunks unused in their
ring's current frame, peak bytes used per frame including alignment, and interval allocation churn.
The copy and ring counters are reported under `whole_log_only`.

### Submission and upload accounting

`PS2X_METAL_BIND_STATS=1` reports identical and requested bindings that reach Metal's draw preparation,
after the existing dirty flags have coalesced setters. It compares pipeline, depth, depth clip, cull mode
and scissor independently, buffer slices by Metal buffer and byte offset, and textures and samplers
after the dummy/default substitutions. The observation resets whenever an encoder ends, including for
blits. `PS2X_METAL_BIND_DEDUPE=1` suppresses identical calls within that encoder. The stats include
actual skips and thread CPU time inside draw preparation. Keep stats set on both sides of that comparison.

Keep the texture checks in separate runs. With normal post-hash skipping enabled,
`PS2X_HW_PENDING_COMPARE=verify` checks pre-hash candidates against the existing skip decision. Use
`PS2X_HW_PENDING_SKIP=verify` separately to check the post-hash comparison, and `PS2X_HW_PENDING_BLOCKS=0`
separately for the block-list reuse reference. Use `PS2X_HW_UPSTATS=1` for interval counts. The new
`bytes probed` field sums input lengths passed to `memcmp`, including failed probes.

The pre-hash candidate must be an entire upload with matching rectangle and live queue ID, no wrapped
page range or target overlap, and the same latest writer for every block. Palette loads have their own
queued-writer check. Reusing the rectangle's block list alone grants no permission to skip after an
overwrite or retirement. Saved data covers cache hits and total skips. It contains no paired verification
for partial overwrites, palette changes, wrapping or target overlap on the newer source.

`PS2X_RENDER_THREAD_LOG=1` counts contended GS producer reservations, consumer reads and drains.
Each completed spin episode records whether work became ready during the spin, before the condition
variable needed to wait, or after entering its wait path. The latter does not measure time physically
parked. The older blocked-time reports cannot show whether shortening a spin would save CPU time.
Frame depth and pacing use the existing values. Try a lower budget for one role at a time through
`PS2X_GS_CONSUMER_SPINS`, `PS2X_GS_PRODUCER_SPINS` and `PS2X_GS_DRAIN_SPINS`. Their defaults are
4,000, 2,000 and 4,000 iterations respectively, and zero goes straight to the existing wait predicate.

Across printed base intervals, 6,076,783 of 13,010,801 whole transfers were skipped (46.71%), and 1,540,361 of 1,541,530 cache lookups hit (99.92%). Repeated binds and memo hits bypass those lookups. The audio logs recorded 562,598 dropped frames in base, 56,167 in gsprof, 46,413 in high and 69,845 in native, including startup. These totals cover different durations and exclude any unreported tail.

The later launcher recording `perf_20261215_204711.csv` matches the local `08c0ca8` build stamp.
Its launcher log identifies Apple M2 Metal, 4:3 and VSync enabled. The recorded log does not establish
internal scale or MSAA for that session. Over 281 samples in 4.683 seconds it averaged 60 FPS with
16.721 ms p99 and zero underruns. 280 samples had 11 draws. The single 123,026 ms GS batch included work
outside this window, so it is excluded from the timing summary. This recording establishes a light workload.

## Fixed 2× engine candidates

The saved F4 recordings below cover seconds 20–119.4 and exclude startup and the overlapping
Shift+F4 histories. The 22:33 launcher log names its CSV and the local ARM64 ThinLTO build stamp
is `432ffef`. The 22:12 recording used `8c2416f`. The captures used different builds and routes.

| Recording or candidate | Power mode | Game samples | Game FPS | p99 ms | Over 20 ms | Over 33.33 ms | Underruns |
|---|---|---:|---:|---:|---:|---:|---:|
| `perf_20261215_221215.csv` | Unknown | 5,964 | 60.00 | 16.781 | 1 | 0 | 0 |
| `perf_20261215_223329.csv` | Low Power, owner reported | 3,323 | 33.44 | 58.231 | 2,821 | 1,005 | 1 |
| Updated engine | Automatic and Low Power pending | — | — | — | — | — | — |

| Recording | Elapsed window | Game FPS | p99 ms | Over 20 ms | Over 33.33 ms | Underruns |
|---|---|---:|---:|---:|---:|---:|
| 22:12 | 20–69.7 s | 60.00 | 16.760 | 1 | 0 | 0 |
| 22:12 | 69.7–119.4 s | 60.00 | 16.965 | 0 | 0 | 0 |
| 22:33 | 20–69.7 s | 35.32 | 57.724 | 1,397 | 420 | 0 |
| 22:33 | 69.7–119.4 s | 31.55 | 58.333 | 1,424 | 585 | 1 |

The saved runs leave GPU spans, displayed-frame coverage, temperature, system thermal pressure,
energy per displayed frame and the cause of the late slowdown unknown.

| Switch | Operation and paired check |
|---|---|
| `PS2X_METAL_BIND_DEDUPE=1` | Suppress repeated effective bindings. Compare actual skipped Metal calls and prepare-draw CPU time with `PS2X_METAL_BIND_STATS=1` and `PS2X_HW_CB_LOG=1`. |
| `PS2X_METAL_DIRECT_STREAM=1` | Write standard GS vertices and transient native vertices directly to a fresh slice of the same aligned two-frame upload ring. The slices have frame-local contents. The normal ring-allocation failure path applies. `PS2X_RHI_STATS=1` reports shadow bytes avoided. |
| `PS2X_HW_UPLOAD_LAYOUT_CACHE=1` | Reuse absolute CT16 → T4 and CT32 → T8 offset tables. The GS rechecks source length, queued writers and color/depth overlap before reuse. Wrapped, aliased and incomplete layouts use the reference. Up to 64 maps and 4 MiB of cached offset payload. `PS2X_HW_UPSTATS=1` gives map costs and verification coverage. |
| `PS2X_HW_ADAPTIVE_TEXTURES=1` | On Metal, compare against the current two helpers and against inline creation with `PS2X_HW_EARLY_TEXTURES=0`. The existing queue has up to eight waiting jobs, one to four user-initiated helpers driven by ready work and CPU count, and one helper limit at fair pressure. Serious pressure stops admissions. First use can claim queued work, and a failed helper allocation gets one ordered retry. |
| `PS2X_HW_NATIVE_BATCH_STATS=1` | Count eligible adjacent static opaque world strips, calculate potential saved draws, and identify breaks and same-mesh runs. Record and execution counts are printed separately. No batch submission is enabled. |
| `PS2X_METAL_THERMAL=1` | Observe macOS thermal notifications for the onscreen Metal device. Fair defers new optional HUD upscales. Serious lowers the game and host caps to at most 30 FPS. Critical parks the game at its existing frame-boundary pause point, keeps audio queued, and slows host refresh to 10 Hz. Recovery climbs back one step per 30 seconds of lower pressure. User settings and focus rules still apply. |

Unset each switch to roll back its experiment. The new paths default off while device results are pending.
Adaptive decode also needs the layout switch. It freezes pending source bytes, the converted palette and a
shared immutable map only for eligible larger jobs. The GS classifies glyph textures synchronously. The
existing texture keys, LRU and ordered `TexCreate`/`TexDelete` commands coalesce requests and prevent an
old job from publishing to a new texture. The texture cache log gives nominal bytes and recent recreates
with bounded history. Queue bytes come from `[upload] lazy`, native disc-read service from `VCS_STREAM_LOG=1`,
and first-use helper waits from `[texture-jobs]`. A clipped frame or scene boundary can separate these events.
The game thread owns EE and IOP deadlines, the GS stage owns VRAM and the CLUT, and Metal command encoding
stays on the main thread. Measure active CPU time and runnable delay by role in Instruments before moving
more work. [Apple's thermal notification guidance](https://developer.apple.com/documentation/xcode/responding-to-power-notifications)

Source review kept full history and filtered reflection footprints. Vertex pages, indexed strip batching,
instancing and packet bypass await measured compatible runs and screenshots. The effect and semaphore
traces should decide which GPU changes to try. Keep thermal fallback periods separate from 60 FPS comparisons.

Run `tools/test_metal_report.py` and the standalone `third_party/PS2Recomp/ps2xTest/gs_cache` suite on the
authorized host. Its `gs_cache.m2` tests cover encoder invalidation, native-run barriers, layouts against
swizzled VRAM, palette changes, short writes, overlap rejection, wrapping, eviction, first-use ownership,
and thermal transitions. On-device run `PS2X_HW_DECODE_VERIFY=1` and `PS2X_HW_CLUT_VERIFY=1` with exercised
cases and zero mismatches, then separate `PS2X_HW_PENDING_COMPARE=verify` and `PS2X_HW_PENDING_SKIP=verify`
captures. Decode verification keeps texture unpacking on the GS. Compare threaded delivery separately with
screenshot, glyph, streamed-texture, and save/load checks. Time with verification disabled.

Pair the updated build against itself with the switch off and on, in both Automatic and Low Power Mode.
Repeat in reverse order after cooling. Require sustained near-60 FPS at fixed 2×, p99 at or below 17.5 ms,
stable memory, zero audio underruns or drops, and matching visual, timing, mission and input behavior.
Report early and late windows, presentation coverage and gaps, and any thermal fallback separately. Compare
energy at the same delivered frame rate and amount of play. Record the measurement tool, energy domain and
duration, divide measured joules by frames confirmed onscreen, and report repeats separately. A thermal state
change measures system pressure. A temperature claim needs comparable temperature measurements.

## Regression design for a separate test host

When hardware testing is authorized, compare the same executable with one environment switch changed per
A/B pair. Keep the scene, camera, input, weather, 60 FPS cap, output, VSync and cache state matched.
Compare scale at fixed MSAA, then MSAA at fixed scale. For resolve initialization use
`PS2X_METAL_RESOLVE_INIT=0` versus `1` with `PS2X_METAL_EAGER_CLEAR` unset in both runs, so the separate
GS target clear remains controlled. Match diagnostic switches between sides and compare short gameplay
captures if the machine is within its normal thermal conditions.

Include dense streets, driving, rain, trails, HUD and a pause transition. Check p99, misses against the
16.67 ms budget, host gaps, GPU coverage and duration, queue waits, audio drops and underruns, nominal
attachments, measured memory, image parity and thermal state. Confirm a reduction in allocation clears
with the counter, then check the timing separately. Shift+F4 saves up to 600 preceding game samples on
builds containing `8aa8b73`. Keep the paired game CSV and log from the same run.

Use matching executable hashes, disc revision, a hash of an isolated card copy, game clock, mission flags, input by simulation tick, player pose/velocity, camera transform/FOV, time and weather. Record traffic count and random state when available. Reject mismatches, including a failed load, before comparing performance. Begin at original timing and 4:3. Use the same inputs on PCSX2 with enhancements disabled. Compare aligned lossless images, HUD and alpha masks, collisions, trajectory, animation events, mission transitions and audio onset/queue drift. Compare logical ticks rather than wall-clock timing between hosts. Separate visual enhancements from compatibility baselines. Never apply VCS script opcodes or save paths to LCS.

| Scenario | Controlled fixture to prepare | Primary signal |
|---|---|---|
| Ocean | Saint Mark's fixed road point from `tools/trailer.py`, noon, clear weather, verified water-facing camera | Low-density draw count and idle time |
| Downtown | Same card and time, fixed dense street view and recorded pose | Native vs fallback packets, render and GS time |
| Traffic | Fixed intersection, same traffic seed, pre-roll and vehicle counts | Repeated meshes and collision trajectories |
| Fire and particles | Same timed effects sequence, aligned ignition tick and camera | Alpha order, particle lifetime, peak p99 |
| Rain at night | Red Light District at 23:00 with fixed rain and stationary camera | Trails, reflection, transparency and audio |
| Fast driving | Fixed vehicle and start, identical tick-indexed steering and throttle | Stream request-to-visible delay, speed and collisions |
| High resolution | Replay the same scene, varying only internal scale then only MSAA | GPU timing, attachment sizes, resolves and thermal state |
| Extended session | Repeat one recorded route and safehouse save/load cycle from disposable copies | RSS and allocation plateau, radio drift and mission continuity |

These are planned controls. The existing `tools/lcs_particle_audit.py` and `tools/trailer.py` have useful LCS command examples. The VCS `regress.py`, `bench.py` and `cruise.py` are unsuitable unmodified. No automated PCSX2 parity result is available.
