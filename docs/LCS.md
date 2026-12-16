# Liberty City Stories on the VCS port

This tree is a copy of the GTA: Vice City Stories native port (2026-11-14), turned towards GTA: Liberty City Stories
(PS2, USA, SLUS-21423 v1.01). The two games share Rockstar Leeds' engine (LCS is the older one) and the same Sony SDK
build, so the recompiler, the runtime, the platform layer and most tools carry over unchanged; the game code in
`src/game/` knows VCS's addresses and is off for LCS until each part has its LCS addresses.

An independent project since (docs/DECISIONS.md): the game is `lcs.exe` / `lcs.ini`, the launcher `LCSLauncher`. The
VCS port's documentation is in `docs/vcs-reference/`, kept as the map of what to look for: the same kinds of functions,
data and fixes are expected in LCS at other addresses.

## Apple Silicon audit (2026-12-15)

`PS2X_METAL_TRACE=1` records CPU waits and command-buffer completions in the Metal game log. The stall
report includes the host stage even if that frame never reaches present. Use a paired game CSV and log with
`tools/metal_report.py`. The trace is off by default. [Capture and report details](APPLE_SILICON_BASELINE.md#opt-in-metal-frame-trace)

The [v0.1.7 pipeline and priorities](APPLE_SILICON_AUDIT.md) and [M2 offscreen recordings](APPLE_SILICON_BASELINE.md)
distinguish Metal target size from output size. With 2560×1440 internal rendering and 4× MSAA,
`PS2X_HW_RT_LOG` reported FBP 0 at 640×1472 guest pixels and 2560×4731 texels in seven samples.
Check `rtFor`, `growRt` and the last reader of those rows before attempting to discard them. The
logs also show an unresolved loss of host frames in a separate 1× run. No guest addresses changed.

### Performance recording and the overlay

The launcher runs the game in its build directory (`launcher/model/tasks.cpp`). F3 displays the
overlay. F4 starts or stops `perf_YYYYMMDD_HHMMSS.csv` in that directory, and the log contains
`[perf] recording to` when it starts. On keyboards with media keys use Fn+F4.

Shift+F4 saves the preceding 600 samples (about ten seconds at 60 FPS, fewer
samples near startup) to `perf_YYYYMMDD_HHMMSS_history.csv`. It works with the
overlay hidden and leaves any F4 recording running. Use it just after a hitch or
on entering the pause menu. The history is already in memory. The host writes a
copy after releasing the history lock, so the export itself falls outside the
saved interval. A second snapshot in the same second cannot overwrite the first.

The HUD's SUBMIT
is host time around `UploadFrame`. The appended `worker_ms` and `gs_ms` count elapsed
time including waits. They can overlap the EE phases and one another. `worker_gs_wait_ms`
includes the worker's GS ring, frame limit and drain waits. `frame_queue_ms` measures
from frame build completion through queue admission, including locking and pacing,
even with the GS thread disabled. These timers publish on completion. Compare windows,
since a wait and its enclosing work can land on different rows.

The manual M2 capture `perf_20261215_204711.csv` on 08c0ca8 spans 281 game samples
(4.683 s). It held 60.0 FPS with p99 16.721 ms, worst 19.158 ms and zero audio underruns.
280 rows show 11 draws and none recorded texture creation. It cannot establish a
dense-scene speedup. A 123,026.328 ms GS entry at t=131.4994 s came from accumulating
until the command ring emptied. The GS stage now also accounts at each completed frame.
The offline reports flag batches longer than the selected window and omit that mean.
The old first log summary included pre-F4 samples (1,846 draws per frame). Summaries
now cover only recorded rows, oldest first, including a short final window on close.

The one-second F3 display used adjacent timestamp gaps and kept prepending to a vector.
Replaying the saved base timestamps from seconds 10–30 offline gives a median 240 samples
in the old window and 61 with the same newest-sample cutoff as the control channel.
At 240 samples the old insertion sequence relocates 28,680 existing elements. The new
view moves zero to select that interval. The graph and its percentiles still cover up
to 240 samples. This counts operations only, without timing an updated game build.

### M2 launcher recording at 2× (2026-12-15)

The local ARM64 ThinLTO stamp matches `4845b34`. The launcher log names both captures
and reports M2 Metal, 4:3, 2×, independent timing at 60 FPS and VSync on. Using
`tools/metal_report.py` on `build/perf_20261215_213637.csv --from 20` gives 3,612 game
samples through 80.2012 s, 59.99 FPS, p99 16.699 ms, worst 25.039 ms and zero underruns.
The whole recording includes a 5,596.083 ms first interval with zero draws and two
underruns across the first seven seconds. Keep startup separate in comparisons.

`perf_20261215_213757_history.csv` covers 74.8679–84.8512 s. Its first 321 rows match
the recording's last 321 rows across all CSV columns. The 600 samples average 2,561
draws and 60.00 FPS with p99 16.694 ms, worst 17.666 ms and zero underruns. Neither
capture establishes effective MSAA, GPU duration, memory pressure or thermal state.
There is no 3× comparison here. No guest addresses changed.

### Fanless M2 optimisation follow-up

The `8c2416f` ARM64 ThinLTO build was tested on the M2 at 2× with a reported 1920×1080 display.
From 20.0144 to 119.4185 s, `perf_20261215_221215.csv` gives 5,965 game samples at 60.00 FPS,
p99 16.783 ms, worst 21.559 ms and zero underruns. The 600-sample history through 123.0685 s
starts with the last 381 rows of that recording. Its p99 is 17.618 ms. The player still reported
high temperatures. The launcher log contains no Metal summary or GPU trace, so the drawable
dimensions, thermal state and power are unavailable in this capture.

On macOS, the launcher's **Game → Display → Screen → Output resolution** caps the Metal drawable in
both window modes. The choices are Desktop, 1920×1080, 1600×900, 1280×720 and 960×540.
Desktop is the default. Lower caps preserve the window's aspect ratio and apply on the next launch.
Fixed internal scales such as 2× still set the GS targets. **Match window** uses the capped
output size. A 1280×720 cap on a 1920×1080 drawable reduces its pixel count by about 56%.
The effect on sustained temperatures is unverified.

`PS2X_METAL_SUMMARY=1` records the GS render settings and samples thermal state, process CPU time,
Metal allocation bytes, and drawable dimensions about every five seconds on the host present path.
The windowed report shows observed thermal transitions and peaks. The saved 2× captures predate this
switch. They support 2× as a starting point but leave sustained power and 3× unverified.
[Summary and capture instructions](APPLE_SILICON_BASELINE.md#opt-in-metal-summary)

Source inspection found that failed Metal upload-ring and readback allocations could reach CPU copies.
An upload allocation failure now stops submission and takes the normal shutdown path with a nonzero
exit status. A failed readback leaves its output untouched and returns failure. Both paths await
hardware validation. No guest addresses changed.

The GS history copy takes the readable attachment's full extent. The adjacent plain display copy
uses the visible rectangle. The history reader uses a full-resolution shader that can sample adjacent
texels and applies the recorded GS wrap and clamp. A matching scale in `blurHistoryPick` does not
require identical physical extents. Keep the original copy extents and history selection until
edge coverage is verified. The existing target and RHI stats now include effect copy payloads and
upload-ring sizes to measure before reducing either. The game limiter and SDL host pacing still
use their existing deadlines and precise delays pending CPU and deadline measurements.

### M2 Low Power Mode review · 15 December 2026

The player reported Low Power Mode for `432ffef`. The paired launcher log confirms 2×, 4:3,
VSync and a final 60 FPS cap. The launcher reads the game's exported settings. In the 22:33
schema, **Game → Display → Screen → Output resolution** follows **Window mode**. Desktop
is selected by default. The saved INI has no output cap. The actual drawable size is unknown.

The 22:33 ARM64 game build contains the selector. A newly opened launcher reads that schema
from disk. An already running launcher could keep an older schema if a rebuild refreshed the
disk cache, or keep the previous folder's schema if the new folder had a fresh cache.
The launcher source now reloads the selected build's fresh schema when opening **Game**
and reports export failures. The launcher self-test covers replacing a schema, switching
build folders and reading a saved output cap. The existing local app can read the current
schema on a fresh launch. The refresh fix takes effect after a launcher rebuild.

Using `tools/metal_report.py --from 20 --to 119.4` on each recording gives the same elapsed
window. Builds and scenes differ. The earlier power mode, thermal state and GPU times are unknown.

| Recording | Samples | FPS | p99 ms | Worst ms | Underruns |
|---|---:|---:|---:|---:|---:|
| `perf_20261215_221215.csv` | 5,964 | 60.00 | 16.781 | 21.559 | 0 |
| `perf_20261215_223329.csv` | 3,323 | 33.44 | 58.231 | 71.770 | 1 |

Across the full second recording from 20 s, 247 of 3,865 intervals exceeded 50 ms. The first
543 history rows overlap it. To check streaming as a cause, filter both CSVs to 30 ≤ t_s < 119.4,
2,000–2,599 draws, zero texture uploads and positive host_ms. Median gl_ms rose from 1.714
to 26.232 ms (358 and 743 rows), game_ms from 4.038 to 8.395 ms. Host and game measurements
overlap. UploadFrame includes GS command execution and waits. Compare its thread CPU time
(`PS2X_HOST_SPIKES=20`) with elapsed time and a separate Metal trace before tuning the driver path.

* With high thread CPU, measure repeated bindings with `PS2X_METAL_BIND_STATS=1`. The GS
  submit lambda rebinds constants even when updateConstants skips a write. Metal reissues
  cull-none on every pipeline change. Preserve encoder resets and dynamic offsets.
* With high GPU time, compare 2× and 1× at fixed output. Count history bytes with
  `PS2X_HW_TARGET_TRACE=1`. After the first two log summaries only 37 of 3,541 blends
  sampled older history. At 60 FPS older pictures preserve the intended trail age.
* For unified memory, measure the transient vertex bytes copied into the CPU shadow then
  the shared ring in MetalDevice::updateBuffer and placeBuffer. Only streams proven fully
  rewritten before every reuse qualify for direct ring writes. resolveBuffer restores persistent
  data from the shadow across frames.
* Low-priority cleanup in gs_hw.cpp is the unconditional lastFrameInfo string and lock per
  batch. Its two readers serve black-frame dumps and burst captures. Preserve both diagnostics.

### Metal target initialization

`PS2X_METAL_RESOLVE_INIT=1` skips the allocation clear on a fresh GS resolve texture when Metal can encode
its full first write immediately. The GS still resolves every dirty source at its first read. The default uses the
allocation clear, and `PS2X_METAL_EAGER_CLEAR=1` takes precedence over the experiment.

`PS2X_HW_TARGET_TRACE=1` logs where Metal GS extents grew, how later operations read them, and the nominal
payload of the active and spare attachments. It is off by default.
[Target trace fields](APPLE_SILICON_BASELINE.md#target-extent-trace)

In the M2 recording, FBP 0 reached 2560×4731 with four samples. Tracing
`RhiExecutor::makeTarget` to `MetalDevice::createTexture` found two full clears for each
new GS target. Metal created a dedicated clear encoder, then `makeTarget` issued a
clear-only pass with the same zero color or depth. The first clear did not count
toward the logged pass total. The new usage hint suppresses that encoder only for
targets that promise this first pass. The normal clear still runs on every reuse.
No extent, alias, resolve, depth or history rule changed. `PS2X_METAL_EAGER_CLEAR=1`
restores the original behavior. `PS2X_RHI_STATS=1` now counts avoided clears per
interval. The change affects allocations, so steady-state savings may be zero.
There is no post-change device measurement yet.

### Checking queued re-sends before hashing

The M2 base log reports 6,076,783 skipped whole transfers out of 13,010,801.
Those skips still hash the incoming bytes. The GS sample includes 4.0% in
`hashBytes` in one five-second window. The aggregate skip count includes
page-generation hits and cannot predict the number of byte-comparison hits.

The opt-in `PS2X_HW_PENDING_COMPARE=1` checks the last queued ID at the destination.
Only an intact, byte-identical whole transfer with the same format, stride,
rectangle, no target overlap and the latest writer of every block can return
before hashing. No raw pointer survives queue retirement. Changed texels, palette
replacements and competing writers fall through to the original checks.
The default is off. `PS2X_HW_PENDING_SKIP=0` and its existing verification mode
also disable this experiment.

With `PS2X_HW_PENDING_COMPARE=verify`, keep every original decision and flag
any proposal that the old code would have written. `PS2X_HW_UPSTATS=1` reports
probe and match counts, matching byte totals and disagreements by interval.
Only verification mode checks disagreements. A disagreement is a blocker.
Before enabling by default, compare GS busy time, p99 and images with identical
inputs, including dynamic textures and framebuffer feedback. Failed comparisons
cost extra reads. No runtime benefit or visual parity has been measured yet.

### Storage for queued texture writes

The M2 base log's `[upload] lazy` intervals total 6,931,160 deferred transfers.
Each used to copy a scratch block list into its own vector. `deferUpload` now fills
the owning vector directly. Both obsolete and materialized entries release it after
the block counters are updated. The pool keeps at most 256 cleared lists of up to
512 two-byte IDs each (256 KiB payload). Sorting, deduplication, overwrite tracking
and materialization order are unchanged. `PS2X_HW_UPSTATS` logs how many requests
received a pooled vector. A reused vector can still grow. The copy count follows
from the source and logged requests, without a post-change timing measurement.

### Repeated upload rectangles

In two M2 gsprof intervals `GSMem::RectBlocks` accounts for 1.5% of GS samples,
across all callers. On a matching re-send, `UploadImage` used to enumerate, sort
and deduplicate the very blocks already stored by `deferUpload`. A live queued ID
and equal format, base, stride, destination and size now allow reading that list
in place. The renderer still checks the latest writer of every block, live count,
hash, byte count, rectangle and target overlap. A stale ID falls back to rebuilding.
No new texture or block storage is retained.

`PS2X_HW_PENDING_BLOCKS=0` forces reconstruction. Either existing verification
mode (`PS2X_HW_PENDING_SKIP=verify` or `PS2X_HW_PENDING_COMPARE=verify`) uses the
rebuilt list and compares any reusable list with it. `PS2X_HW_UPSTATS=1` reports
reuse, verification and mismatch counts separately. A mismatch blocks rollout.
No new hardware timings or runtime verification counts are available yet.

## The disc

- `SYSTEM.CNF`: `BOOT2 = cdrom0:\SLUS_214.23;1`, `VER = 1.01`, NTSC. The executable is 2,994,708 bytes, SHA-1
  `9b021b4c4e42087bb9b374709f26cf67744b75ab` (VCS's: 3,993,368).
- The same IOP modules as VCS (`MODULES/`: CDSTREAM, CDVDSTM, IOPRP300.IMG, LIBSD, MCMAN, MCSERV, PADMAN, SDRDRV,
  SIO2MAN); CDSTREAM.IRX is 42,320 bytes (VCS 48,540), the others have VCS's sizes.
- Differences from VCS's disc: textures are `.CHK` (VCS `.XTX`): `SPLASH/*.CHK`, `CHK/PS2/GAME.DTZ`; no `FRONTEND/*.PSP`
  menu files (the menus live in the code); data in folders: `DATA/MAIN.SCM` (VCS: the root), `MODELS/*.IMG` + `.LVZ`
  per area (COMMER, INDUST, SUBURB, UNDERG; VCS: BEACH, MAINLA, MALL), `TEXT/ENGLISH.GXT` only, `ANIM/CUTS.IMG`,
  movies `MOVIES/DM.PSS` and the three Rockstar logos (no INTRO / STINGS).
- Audio: `AUDIO/CUTSCENE/*.VB`, `AUDIO/MUSIC/*.VB` (the radio stations), `AUDIO/NEWS/*.VB`.

## The executable

- Ghidra 12.1.4 + ghidra-emotionengine-reloaded v2.1.39 (`tools/ghidra_analyze.py`, 92 s of analysis): 5,537
  functions; `tools/find_missing_functions.py` adds 377 that are only referenced indirectly (VCS: 9,550 + 833).
- ps2_analyzer: the same SDK libraries as VCS (libgraph, libdma, libpad, libcdvd with streaming, libmc, libmpeg / ipu,
  libsdr, libsif, libfileio, Deci2), 141 to stub. Their layout is VCS's, shifted: e.g. sceDmaSend 0x35FC48
  (VCS 0x448970), sceDmaPause 0x88 bytes later in both; scePadRead 0x360760 (VCS 0x449488).
- `game/lcs/overrides.toml`: the LCS twins of every VCS entry (TODO handlers, `_lf_bind`, libfileio's directory calls,
  libcdvd's cdvdfsv calls), found by `tools/xmatch.py` and confirmed by the analyzer's names.

## Tools added for LCS

- `tools/xmatch.py`: finds functions of one executable in the other by their code, link-time addresses masked (jump
  targets, `lui`, absolute low halves; stack offsets and branches kept). The way to carry VCS's hooks across: VCS
  address -> its function -> the same code in LCS.
- `tools/compat_symbols.py`: run by recompile.py; declares and stubs the VCS functions `src/` names directly (34) that
  LCS's generated code lacks, so `src/` still compiles and links. A stub that runs says `[compat] ... called` and stops.

## What is off for LCS, and why

- The VCS override block (`src/game/vcs_overrides.cpp`, `applyVcs`): registered for VCS's executable only, so it never
  applies. It installs every game hook: widescreen, HUD, frame rate, native rendering, native sound and streaming
  (the IOP is emulated for LCS), the pause menu, aim, cameras, timing fixes.
- Set off in `src/main.cpp`: the player's bindings (`VCS_INPUT_MAP=0`: the runtime's own pad mapping; the bindings also
  write VCS's camera / aim / radio memory), the game's volume levels (`VCS_GAME_VOLUME=0`). VCS's trainer is not built; LCS has its own ("Trainer" below).
- Data folder: `%LOCALAPPDATA%\LCSRecomp` (VCS: `VCSRecomp`), so LCS never touches a VCS memory card.
- The launcher (`LCSLauncher`) names LCS; its look (sunset, palm trees, pink) is still Vice City's.

## Status (2026-11-14)

**The game boots and plays**: legal screen, loading screen, the intro cutscene (Toni arriving), then gameplay with
the HUD and the first mission's marker - the recompiled LCS code on the port's D3D11 renderer, everything else
emulated (no LCS-specific enhancement yet). Checked in hidden test runs only (screenshots), with the runtime's own pad
mapping (Shift = Cross, Enter = Start, arrows / WASD).

What it took, in order (each in `src/game/lcs_overrides.cpp` with its reason, `LCS_*` switches to undo):

1. **Movies skipped** (`LCS_MOVIES=1` plays them, emulated): `Play` 0x35A020 (VCS 0x40D8B8), found from the movie
   paths' references (`FUN_001F3728` loads RSNY / RSLEEDS / RSNORTH / DM.PSS). Emulated, the first logo never ended.
2. **Runtime allocations out of the game's heap** (`LCS_RUNTIME_HEAP=0` undoes; runtime change in
   PS2RECOMP_PATCHES.md): the legal screen stayed for ever. Chain, each step found with the tools below:
   the text loader (0x3326A8, `CText::Load`-like: TABL / TKEY / TDAT chunks of `TEXT\ENGLISH.GXT`) read the whole file
   without finding its sections - its 32 KB buffer (`FUN_00150E68(0x8000)`) was address **1** (`VCS_STREAM_TRACE`)
   - the heap (CMemoryHeap-like at 0x406D50 over 0x673168..0x1AFE000; large blocks in a size tree, `FUN_00150530`,
   OOM handler 0x1F3318 "MAIN MEMORY ALLOCATION FAILURE") had a free-tree node with children 0xFFFFFFF9 /
   0x10002400 (`LCS_TRACE_ALLOC`, `peek`) - written by `free(1)` (`VCS_WATCH` on the node, `VCS_WATCH_STACK`) from
   `FUN_0020D188` (a refcounted vector at 0x42A9D8, called from the GAME.DTZ loader `FUN_001045A8`) whose old array
   held 1 instead of a pointer - a write `VCS_WATCH` never saw: a **host** writer. `LCS_HWBP=673190` (x86 debug
   registers) caught it in the runtime's `sceGsResetGraph` stub, which builds its GIF packet with `guestMalloc` - and
   `SetupHeap` had made the runtime's heap the game's own heap region. VCS never hit it (its allocations there were
   not live yet when the stub ran, presumably).
3. **Disc streaming native, LCS's protocol** (`VCS_NATIVE_STREAM=0`: through the IOP): LCS's CDSTREAM differs from
   VCS's - an accepted read answers **0** (VCS: 1; the model streamer `FUN_0018F648` re-sends until 0), and two more
   client calls: fn 3 wait(channel) 0x1F6EA0, fn 4 head LSN 0x1F6DE8. `vcs::StreamLayout` (game/vcs_stream.h).
4. **A function only reached through a pointer**: 0x20CE98 (32 bytes, between two mapped functions; the log's
   `[guest-branch:missing-target] ... target=0x20ce98`, thread 1 dormant). `game/lcs/manual_functions.csv` (kept by
   make_config.py; find_missing_functions.py rewrites extra_functions.csv). Expect more of these: each is one line.
5. **The runtime's fixed pools out of LCS's memory** (`LCS_RPC_POOLS=0` undoes; runtime change in
   PS2RECOMP_PATCHES.md, `PS2X_RPC_POOL_BASE`): skipping the intro cutscene hung about half the time (black screen,
   `CTimer::m_FrameCounter` stopped, the main loop alive), letting it play never did. The hang was a model converted
   from corrupted data: guest samples in a RenderWare list walk (0x31E820) that never got back to its head, reached
   from the model loader (0x18E4B8 / 0x18EC8C); `LCS_CHECK_LISTS` caught the list (owner 0x1F0EF5C, nodes pointing
   past RAM) - always inside model 171's buffer. `LCS_CHECK_READS` (each streamed file compared with the disc before
   its conversion) showed 22-56 bytes changed in it, always at the absolute address 0x1F1008C, with values of the
   sound driver's RPC client (0x3F60C0, 1444 = its buffer size): the runtime's emulated `sceSifBindRpc` /
   `sceSifCallRpc` keep their server structures at a fixed 0x1F10000 (RPC packets 0x1F00000, TLS 0x1F20000, boot mode
   0x1F30000), in the middle of LCS's streaming heap (0x634140). Whether the write landed on a live part of a model
   depended on where the model was placed - hence one run in two. Now packed at 0x6C000..0x77000 (the EE kernel's
   area, below the runtime's heap move): 11 of 11 skips fine. Ruled out on the way: the native streaming's timing
   (`VCS_STREAM_SYNC=1`, `VCS_STREAM_DELAY_MS`), the IOP's writes (`PS2X_TRACE_IOP_WRITES`), the VU0 natives
   (`PS2X_VU0_NATIVE=0`), the HLE renderer (`PS2X_HLE=0`), the pad report (`PS2X_PAD_TRACE`).

Open:

- **IOP modules loaded twice** at boot (`[IOP] module arena exhausted`, MCMAN falls back to HLE): LCS reboots the IOP
  with IOPRP300.IMG between two loads; the runtime's reboot does not unload the first set. Harmless so far.
- **Recompiler**: resuming at the delay slot of an unconditional branch continues at the fall-through, not the target
  (seen in FUN_0020D188's generated code at 0x20D29C; the normal path is right). Latent.
- Sound (emulated IOP: unchecked by ear), saves, missions beyond the first, frame rate, widescreen, controls: none of
  VCS's work applies until its addresses are found (`tools/xmatch.py` first, then by hand).

## Addresses found (LCS <- VCS)

How each was found: `xglobal` = `tools/xglobal.py --vcs-lcs` (the code around VCS's uses, found in LCS; the votes
agree), `scan` = memory snapshots of a running game, `decomp` = `tools/eedecomp.py`.

| What | LCS | VCS | How |
|---|---|---|---|
| `CWorld::Players[0].m_pPed` (a player is 100 words: Players[i] at +i*400) | 0x408E40 | 0x4E4910 | xglobal (2 sites), decomp |
| `CWorld::PlayerInFocus` (byte) | 0x3D9BC8 | | decomp of 0x107278 |
| `FindPlayerVehicle` | 0x107278 | | decomp: Players[focus] -> +0x538 ? +0x534 : 0 |
| ped: position | +0x30 | +0x30 | decomp 0x107170 |
| ped: `m_pMyVehicle` / in a vehicle (word) | +0x534 / +0x538 | +0x480 / state +0x8C4 == 0x37 | decomp 0x107278 |
| `TheCamera` | 0x43BBF0 | 0x6F44D0 | xglobal (42 sites agree); +0x30 its position (0x107390) |
| `CPad` 0 | 0x408C60 | 0x5147A8 | xglobal (4 sites) |
| `CTimer::m_snTimeInMilliseconds` | 0x3D9B70 | 0x4CD104 | scan (+~1000 / s), 637 code uses (VCS 581) |
| `CTimer::m_FrameCounter` | 0x3D9B6C | 0x4CD124 | scan (+1 a frame, 30 / s at the PS2's rate) |

CTimer's code changed between the games (xglobal finds none of its sites); the rest of CTimer is around
0x3D9B6C..0x3D9BC8 (much-used words at 0x3D9B8C, 0x3D9BA0, 0x3D9BC0: the time step / scale candidates, unchecked).

## Controls (2026-11-14)

The VCS port's bindings (`src/game/vcs_input.cpp`: keyboard / mouse / gamepad -> the DualShock 2 the game reads) are
on for LCS. Its game addresses are a `vcs::input::GameLayout` (VCS's by default), LCS's set in `lcs_overrides.cpp`;
what is 0 there is off. Working: every binding (the F2 menu's Keyboard & mouse and Gamepad pages), the gamepad with
its options, the mouse as the right stick (once a game frame: the frame counter), the Driving keys (W / S / Space in a
vehicle: the player's vehicle fields). Not yet: the mouse turning the on-foot camera itself and the scopes (TheCamera's
CCam layout unchecked), the radio and weapon changes on the wheel (vehicle radio field; camera mode), free aim, the
car camera, the pause menu's mouse (VCS-only modules, `GameLayout::extras` off).

## Performance (2026-11-15)

The game ran in slow motion: 23 vblanks a second (the PS2: 60), so ~38% of real time - the frame took 43 ms, of
which the GS stage 37 ms (`perf`: `gs_ms`, `worker_ms`, `tex_decode_us`). Three fixes, measured at the first
mission (hidden run, ThinLTO):

| | vblanks / s | frame ms | game ms | render worker ms | GS stage ms | texture decode ms |
|---|---|---|---|---|---|---|
| quick build (none), before | 22.9 | 43.6 | 18.8 | 42.8 | 37.3 | ~31 |
| ThinLTO (`--opt lto`) | 25.3 | 39.5 | 19.7 | 38.8 | 37.8 | ~31 |
| + textures keyed by content | 35.6 | 28.1 | 4.0 | 27.5 | 6.0 | 0.03 |
| + VU1 microcode compiled | 60.0 | 16.7 | 3.2 | 4.8 | 5.3 | 0.03 |

- **Textures**: LCS re-sends its textures every frame in another format than they are read in (T4 as CT16, T8 as
  CT32) and loads the CLUT into one of the texture's pages right after; the GS backend's cache keyed such textures
  by page generations and missed every time (~25 MB decoded a frame). Keyed by the upload's content now
  (`PS2X_HW_CONTENT_KEY_ANY`, runtime; set by `lcs_overrides.cpp`, `LCS_TEX_CONTENT_KEY=0` undoes). VCS avoided this
  with hooks that name textures by the game's raster.
- **VU1**: `game/lcs/vu1_uploads.txt` was empty, so every VU1 microprogram was interpreted. The 23 uploads LCS makes
  (`PS2X_LOG_MPG_SOURCES=1` through the intro and the first mission, walking and driving) are listed there now;
  `tools/vu1_recomp.py` compiles them (50 programs, 2970 pairs; `tools/recompile.py` runs it).
- The game itself now runs as on the PS2: 30 game frames a second, its clock at 1000 ms a second.

## Frame rate (2026-11-15)

The VCS port's frame-rate module (`src/game/vcs_framerate.cpp`) runs on LCS with its addresses (`vcs::FrameLayout`,
set in `lcs_overrides.cpp`): the settings (F2 -> Display: **Game timing**, **Frame rate cap**) work as in VCS -
frame-rate independent at 60 by default, up to 240. LCS's addresses (VCS's in brackets):

| What | LCS | How |
|---|---|---|
| `CTimer::Update` | 0x2B4CF8 (0x2F4960) | the only caller of the timer read |
| kernel timer read | 0x368ED8 (0x451C00) | xmatch (unique) |
| VBlank counting callback (`*(obj+4) += 1`) | 0x2B5528 (0x317AC8) | xmatch (2 identical leaves; the one the VBlank chain calls) |
| the limiter | 0x2B5400 (0x3179A0); its `WaitVBlank` 0x2D9360, called at 0x2B54A8 (ra 0x2B54B0), object in `$s2` | xmatch, mipsdis |
| CTimer's last ticks (64-bit) / frame ticks / time scale / step / step not clipped | 0x3D72D0 / 0x3DA0D8 / 0x3D9CE4 / 0x3D9B8C (`$gp`+0x2C9C, gp 0x3D6EF0) / 0x3D9D9C | decomp of Update |

Differences from VCS, and the instruction patches they needed (`game/lcs/overrides.toml`, full recompile):

- LCS clamps the step to 0.5 inline in Update (no call to hook): the constant (`lui $at, 0x3F00` at 0x2B4EC0) is
  0.208 (1/240 s) instead. Checked: a forced 1/144 s step (`VCS_TIMESTEP=144`) gives 6.95 ms of game time a frame.
- The dead `step < 0.5` branches above 100 fps, found by pattern (`lui 0x3F00` -> `c.lt.s` -> `mul.s` -> `lui 0x3F80`
  -> `div.s`; the same search finds VCS's patched site): the ped's animation movement (0x1D5978, VCS 0x1F2158) - at
  144 fps Toni walked a third of the distance and the intro left him 13 m from where it does at 30 - and the cutscene
  objects' (0x2B75A8, VCS 0x31B19C). Both 0.001 as in VCS.
- Measured at the first mission (W for 1 s and the stop; the car accelerating 3 s): 30 fps 4.3 m / 27.6 m, 60 fps
  4.05 m / 26.9 m, 144 fps 3.5 m / 25.8 m (VCS saw sprinting 5-11% slower at 200-240 fps).
- Not ported yet (each a VCS fix whose LCS twin is not found): the HUD's flashing on the frame counter (2D pass), (the
  wheels' rolling resistance: done 2026-12-12, "Cars coasting above 30 fps"), cars / bikes in water, boats'
  rudder, bike lean, moving platforms, the follow cameras' automatic turn (`max(step, 1.0)`), and the per-frame
  effects (lightning...: `src/game/vcs_*_timing.cpp`; mission meters since 2026-12-12, below). `tools/stepscan.py` lists LCS's step
  comparisons to start from.

### Mission meters above 30 fps (2026-12-12)

The user's report: Smash and Grab's "Leone" bar ran out too fast at high frame rates, so the mission could not be
finished. The script VM runs each script once a frame, and some missions move a meter by a fixed amount each pass,
which on the PS2 was always 1/30 s.

- **Smash and Grab = VIC5, mission 51.** Its counter is `03C9 DISPLAY_ONSCREEN_COUNTER_WITH_STRING $0FA6, 1 (bar),
  'VIC5_H'` (+0x12BF). VIC5_H is "Leone" in the disc's GXT (`build/analysis/ENGLISH.GXT`). While one of five peds
  ($0F67..$0F6B, `011D` each) lives, the subroutine at +0x14FF goes to +0x1595: `$0FA7 += 1`, `IF $0FA7 > 5`,
  `$0FA6 -= 1`, `$0FA7 = 0`. In the game it runs every 6th frame: 20 times a second at 120 fps. Measured hidden (the
  trainer's mission launch, the bar sampled each second):
  - 120 fps: 3.4 points a second, empty in 30 s.
  - With the fix: 0.84 points a second, the PS2's 0.83 (5 passes a second, -1 per 6), about 2 minutes.
- **Rollercoaster Ride = SAL4, mission 57.** Its counter is $0F7D, 'SAL4_C2' = "Susto" (fear). It uses frame counters:
  - Below speed 14: `$0F7F += 1` (+0x1BD8), -1 fear every 21.
  - Above speed 23: `$0F7E += 1` (+0x1BF1), +1 every 16.
  - In the air: `$0F7D += 1` (+0x1C80) every frame.

  At high frame rates the fear rose and fell faster with the same driving. Read from the script, not played.
- **How they were found.** Scratchpad scans of `build/analysis/lcs_scm/MAIN.SCM` (the mission table is at file offset
  0x648A; a mission's code runs from `table[n] + 8`):
  - every on-screen counter (`03C9` / `0155` on a global) and each arithmetic write to it;
  - the frame-counter pattern `X += c; IF X > N`;
  - small float constants added each pass.

  Most hits are clocks (hour > 23, minute > 59), timer-gated changes (DONH2's meter moves only after
  `IF TIMERB > 111`) or damage events (SAL4's +3 when the car's health drops by more than 7). Leads not read to the
  end: SALS6's cruise speed ±0.25 a pass, SAL4 $0F73 and SAL8 $0F73 (an action every 300 / 5 passes), MAR4 $0F78,
  DONS7 $0FC0, JDT6 $0FD6 -= 0.05.
- **The fix** (`src/game/lcs_script_timing.cpp`): LCS's VM is GTA3's, and commands 0..99 are one function, 0x10A9A0
  (a0 the script, a1 the command, the IP past the opcode). Its jump table at 0x3A6320 points into the function itself:
  08 / 0C add / subtract a constant to a global int, 09 / 0D a global float, 0A / 0E a local int, 0B / 0F a local
  float. The hook looks at 0x08..0x0F only. At a listed site it checks the opcode and operands, scales the amount by
  `ms_fTimeStep / (50/30)` (integer counters keep the fraction) and moves the IP on. Active with independent timing,
  or original timing at 60; never at 30. Supporting facts:
  - The loaded mission starts at IP `*(0x3D9C24)`: LOAD_AND_LAUNCH (0x268084) copies it to ScriptSpace + that, and
    GOTO's negative targets are relative to it.
  - Variables (0x1098D8): 0x0A / 0x0B are TIMERA / TIMERB (locals 104 / 105, +0x200 / +0x204). 0x0C + n is local n
    from the frame (+0x208). Globals are at ScriptSpace + 4 × index. An array index out of range is clamped to the
    last entry.
- **Switches.** `LCS_SCRIPT_TIMESTEP=0` turns it off. `LCS_SCRIPT_TIMESTEP_LOG=1` prints each site's runs and its
  unscaled vs applied amounts every 2 s. The log's `[script-timing] ... on the time step` line marks a site's first use.

### Cars coasting above 30 fps (2026-12-12)

At 120 fps a car let go of the gas stopped far sooner. Measured on the Callahan Bridge, 1000 -920.5 facing west: the
trainer's car set to 30 m/s, then no input, the speed read from +0x70 on the game clock.

| Vehicle | 30 fps | 120 fps | 120 fps, fixed |
|---|---|---|---|
| Kuruma | 52.6 m | 20.3 m | 54.0 m |
| PCJ-600 | 61.6 m | 25.2 m | 63.0 m |

- **Where.** CVehicle::ProcessWheel is **0x327C40** for cars and **0x3285A8** for bikes. Neither has VCS's constants
  in its code. The car one was found as the big function called 4 times from one caller (0x13B810), with the same shape
  as VCS's 0x3E6C18: the `|gas| < 0.01` test, then 200, 500 and model 169.
- **The cause.** With no gas and no brake, the wheel's brake is `*(*0x3D0238 + 4)` / mass, applied once a frame and
  never multiplied by the time step. That value is the handling manager's wheel friction, 0.9: GTA3's
  `mod_HandlingManager.fWheelFriction`. The factors are:
  - bikes: x 0.6, over mass + 200;
  - under 500 kg: x 0.1;
  - model 169: x 0.2.
- **The fix** (`src/game/lcs_physics_timing.cpp`). VCS has the constant in its instructions and needed a patch of the
  recompiled code; LCS reads it from RAM. The other 13 readers of 0x3D0238 index the handling records, not this field.
  The two ProcessWheel hooks write the friction x min(1, step / (50/30)) before every call. The game's own value is
  re-read if it ever changes. Active with independent timing, or original timing at 60. `LCS_PHYSICS_TIMESTEP=0` turns
  it off.
- **Not looked for in LCS.** VCS's other per-frame vehicle pushes: the body under a wheel, a bike's brake wobble, rotor
  blades against the world, and the fire truck's water cannon.

### Rain above 30 fps (2026-12-12)

The user asked whether the rain looked right. At 120 fps it was mostly gone; with it forced in Chinatown at 13:00 it
fell in bursts. Six screenshots 1.3 s apart, taken 20 s after the rain started: heavy in two, nearly nothing in four.
At 30 fps it was dense in all of them.

- **The cause** is VCS's (game-internals.md, "Rain"). CWeather::RenderRainStreaks is **0x326680**; xmatch misses it
  on relocations, and it was found by its `andi 0xF00` after rand. It has 35 slots of 0x1C, and each free one starts a
  streak when `(rand & 0xF00) == 0`: rand is 0x34FCE0, the roll's return 0x326B28. A streak is 8 m up, falls at 12 m/s
  and lives 4 s on the ms clock. The roll is made every frame:
  - at 30 fps the 1-in-16 waits (~0.5 s) spread the slots out;
  - at 120 fps all 35 refill within ~0.1 s of each other, fall past the camera together, then none for ~3 s.
- **The fix** (`src/game/lcs_effects_timing.cpp`, as VCS's `vcs_effects_timing.cpp` 13): the roll fails (rand answers
  0xF00 and the seed is left alone) on frames that are not PS2 frames. A frame counts as a PS2 frame when 1/30 s of the
  game clock has passed since the last one; this is decided once a frame, from the clock.
  - With the fix the same six screenshots show steady rain.
  - It is active with independent timing, or original timing at 60. `LCS_EFFECTS_TIMING=0` turns it off.
- **The other rolls made every frame** (2026-12-12). `LCS_RAND_LOG=1` prints rand's calls a second by return address,
  and the lightning bursts, every 10 s. The sites whose rate is 4x at 120 fps than at 30 roll once a frame. In rain in
  Chinatown, fixed in the same hook:
  - **Lightning** (CWeather::Update 0x324C50, VCS 0x3E3720):
    - Outside a burst, `(u16)rand < 200` starts one (0x324EC0), and it fails between PS2 frames.
    - In a burst, `(u8)rand < 0x20` ends it (0x324E10), and it is held (no end) between them.
    - When it ends, the start frame `$gp + 0x32D8` is set so that the length the thunder is timed from (frames,
      at most 20; thunder at end + (20 - n) x 150 ms) is the burst's length in PS2 frames, from its start ms 0x3DA1D0.

    Measured over ~110 s of rain:

    | | Bursts | Time lit |
    |---|---|---|
    | 30 fps | 28 | 2.5 s |
    | 120 fps | 71 | 3.2 s |
    | 120 fps, fixed | 36 | 2.4 s |

    The difference between 28 and 36 is within the randomness of the sample.
  - **Camera shake** (0x291890 in 0x28FAC8: one rand split into offsets each frame). The value is kept from the last
    PS2 frame.
  - **Rubbish** (0x1F21E0 in 0x1F1C60: `rand & 31` picks one of 32 sheets of 72 bytes at 0x664478; one lying ready,
    state +0x1C == 1, starts blowing). Between PS2 frames the pick names a sheet that is not ready.

  rand is computed on the host by the game's formula (Park-Miller, the seed at `$gp + 0x2288`), so the numbers are the
  game's. Per frame too, but not read: 0x220CEC (`rand % 29`, 19 a frame), 0x23A8C0 (five words a frame), 0x259C50,
  0x1C94E8, 0x14C2AC, and the particles' own (0x1CE6D0, inside CParticle::Update).
- **Not checked yet**: the other per-frame rain effects VCS has:
  - the drops on the screen (AddRain);
  - the steam after rain;
  - the rain on car bodies and peds. These are particles: the site 0x131714 is already throttled by the particle hooks.

  Also unchecked are the rest of VCS's per-frame effects (lightning, clouds, shake...).

### Above 30 fps: particles (2026-11-17)

VCS's particle timing (`src/game/vcs_particle_timing.cpp`) runs on LCS with a `vcs::ParticleLayout` of LCS's addresses
(`lcs_overrides.cpp`):

- **Found**: `AddParticle` 0x1CD5B8 (its overload 0x1CD580 = xmatch of VCS 0x1E9040, which calls it), `CParticle::Update`
  0x1CE1B0 (the free list 0x3D9DB0's other user, `FUN_001CFF30` frees; decompiled in `build/analysis/decomp/
  lcs_pupdate.c`). The particle record is VCS's (rates at +0x38 / +0x3A / +0x3E, size +0x30 / +0x34, destroy time
  +0x20, next +0x48); the systems differ: 82 of 0x94 bytes at `*0x3D9AF8` ($gp + 0x2C08), particles from +0x90, the
  animation period at +0x42. Update returns at once while 0x3D9CB4, 0x3D9C68 or the byte 0x3D8BA4 is set. 330 calls of
  AddParticle in 64 functions (`build/analysis/lcs_particle_sites.txt`: type and whether the caller reads the particle
  back - 0x1F9B28 and 0x2A7854 do).
- **The emitters without a list** (`ParticleLayout::autoThrottle`): VCS's list of continuous emitters came from
  measuring every scene; for LCS an emitter (call site, entity) that calls on frames at most 2 apart for more than 100
  ms goes at the PS2's rate - a frame's calls together (rain on a car spawns `rain x 4.5 + 1` a frame) - while events
  (shots, crashes) and short bursts pass. Sites that roll a chance every frame make no runs: listed (0x327000, type
  77 in the rain), throttled per call as in VCS. The exhaust rolls one too, but per call it came out too thin (3.4 a
  second against 8.6: its chance a frame was lower at 144 fps), so it is left to the runs (11.7).
- **Measured** (`tools/lcs_particle_audit.py`: a new game, an Idaho idling, driven, a burnout, rain, walking in it, at
  forced steps; game seconds):

  | | 30 fps | 144 fps before | 144 fps after |
  |---|---|---|---|
  | particles made a second | 487 | 3566 | 784 |
  | exhaust (type 65) lives | 267 ms | 56 ms | 271 ms |
  | tyre smoke (66) | 400 ms | 83 ms | 403 ms |
  | 67 / 61 / 75 | 1067 / 1333 / 8033 ms | 222 / 278 / 1771 | 1069 / 1340 / 8007 |

  The rest of the 784 against 487 is the rain on the car (367 against 215 a second: the rain's intensity ramps on the
  clock and the two runs' scenes differ in it). Sparks (type 1) still live one frame (7 ms against 33).
- Not covered by the scenes: fire, damage smoke, water, boats, helicopters, explosions - the runs rule covers them as
  long as they spawn every frame or every other.

Speed: uncapped 130 game frames a second at the first mission (hidden run); the GS stage is the limit (texture uploads
and their hashing).

**Drops in action** (2026-11-18, the user's report: explosions and high speed): `PS2X_TRACE_VU0=1` showed one VU0
microprogram still interpreted - **0x0C00**, 300-660k calls / 5 s (more with more going on), 0.9-1.9 s of the game
thread per 5 s (3-6 ms a frame). It is VCS's "sphere vs three plane sets" (0x0C10) entered two pairs earlier: `B 0x0C18`
with `IADDIU vi4, vi15, 12` in its delay slot (0x0C10's own is vi15+24) - the same code (0x0C10..0x0CE8 hashes as VCS's).
Its native is `sphereClipFrom(.., 12)` in `vcs_vu0_native.cpp` (`PS2X_VU0_VERIFY=1`: 14.4M runs, 0 differed;
`LCS_VU0_0C00=0` interprets it again): 28.6 ms / 5 s now. Measured game frames a second (the frame counter, 2560x1440,
the player's settings, no cap): calm ~105-118, high speed ~140-150, the explosions' fire 69-117 (min 48-55; runs differ
with what burns). The render worker is the next limit there (`worker_ms` ~ the frame).
- **The game thread waited for the renderer** (2026-11-19, the user: down to ~45 fps in explosions and shooting cars):
  with the frames counted right, the game thread's time equalled the render worker's - `PS2X_RENDER_THREAD_LOG=1`:
  ~5 `gs-priv` fences a frame, all waited, 400-590 ms a second. GS CSR reads fence on the worker (SIGNAL / FINISH come
  from GS work), but LCS reads CSR only for FIELD (`ld`, `dsrl 13`, `andi 1`; set at VBlank on the game thread): at
  0x2D9678 (the buffer swap 0x2D9640), 0x1FC938 and 0x35F0F4 (0x35E9D8 / 0x35EA78 read the GS revision at init). Those
  three read without a fence now (`addCsrReadWithoutFence`, as VCS's flip; `LCS_CSR_FENCE=1` = before). After: no
  fences; the game thread in the explosions 2.2-2.3 ms a frame against 5.6-8.2 with the fence (it had followed the
  worker's 5-7.6); four alternating runs: calm 113 -> 126 fps, high speed 126 -> 161, explosions 128 -> 125 (that
  scene's load differs run to run: 73-194 GS draws a frame, up to ~700 in a big fire). What limits the fire now is the
  render worker and the GS stage (each ~10 ms at ~550 GS-path draws: VU1-drawn effects, ~17 us each).
- **`perf` / F3 said 60 fps whatever the rate**: LCS never marked its game frames (`ps2perf::markGameFrame`), so each
  VBlank was a frame; now the frame kick (0x212810) marks them, as VCS's does.

**Loading screens whole** (2026-11-18, the user: "recorta demasiado"): with Wide menus and loading screens a
full-screen picture was enlarged to keep its 4:3 shape on a wide screen - cropped by a quarter, and still tall: LCS's
loading pictures are PSP art (480x272) squeezed into 4:3 on the PS2, so the logo came out 40% taller than in the
picture itself. Now it is enlarged in height only as far as the screen is wider than the PSP's (none at 16:9): stretched
to the width it is whole and in its own shape, the progress bar under the logo as before (gs_hw.cpp; PS2RECOMP_PATCHES).

**Intro movies** (2026-11-18): RSNY, RSLEEDS, RSNORTH and DM.PSS (`Play(path, 0, 0 / 10)` at 0x35A020 from
`FUN_001F3728`, VCS's signature) play through VCS's native player (`game/vcs_movie.h`, FFmpeg) - they were always
skipped, the game's own player never ending emulated. Game > **Skip intro movies** (`display.skip_intro`, off by
default; test runs set `VCS_SKIP_MOVIES=1`). Measured: 168 / 180 / 181 / 2177 pictures, none dropped.
`LCS_MOVIES=0` skips them as before, `=1` the game's own player. `soleQueuedWriter` (runtime) walked every queued writer of each block for each texture lookup; from
the newest, it stops at the first (GS stage time in `bindTexture` 19.5% -> 3.9%).

## Widescreen (2026-11-15)

F2 -> Display: **Aspect ratio** (16:10, 16:9, 21:9, 32:9, Match window) and **HUD** (Keep 4:3 / Stretch) work as in
VCS, Hor+: the camera's view-window setter 0x113478 (VCS FUN_001AB9E0, xmatch: identical code; `RwCameraSetViewWindow`
0x100578 = VCS 0x18F2D8) is wrapped and widens the horizontal extent (`vcs::installViewWindowHook`); the presenter and
the renderer's HUD squeeze (far-plane 2D kept at 4:3) are the runtime's. Checked at 16:9 at the first mission: the view
wider, nothing stretched, the HUD at 4:3 in the middle, trees drawn to both edges.

Not yet: entity culling's side planes (VCS widens `CCamera::IsSphereVisible`'s, FUN_003816F8 at cam+0xB60 / +0xB70;
without it VCS lost buildings, peds and cars in the outer eighths of a 16:9 picture - LCS's twin is not found by its
VCS code shape: watch the edges in the city); the game's own Vert- widescreen option and the cutscene bars setting.

### Radio logos the pack redrew (2026-11-17)

The Audio page's Double Clef (texture 64 x 64) and The Liberty Jam stayed the PS2's: the pack's (and the frontend
pack's) images are the PSP's drawings - The Liberty Jam with a white rim and "THE", Double Clef in other colours - so
the difference (117 for The Liberty Jam) or the brightness's correlation (0.62 / 0.42) failed the rule. After the
rule, a 64 x 64 texture is tried against the Radio/ images by the alpha's and the brightness's correlations summed:
the best at 1.2 and 0.05 over the next (Double Clef 1.43 against 0.91, The Liberty Jam 1.23 against 1.16; the page's
particles and clouds reach 1.03 with some logo, the fist icon 0.86). The Liberty Free Radio logo before that had been
taken for a radar tile: map tiles are matched by structure at 128 x 128 only.

### More texture packs: the frontend (2026-11-17)

The user added two more packs: "Remastered Frontend PCSX2 [LCS]" (made for PCSX2 and this very disc, SLUS-21423: 141
menu / loading / HUD images) and "GTA LCS HD" (PPSSPP, the PSP's: interface plus 3D world textures). `tools/hud_pack.py
install` takes several packs now (the first one's image wins for the same path); installed: v2.1 x256, the frontend,
GTA LCS HD - 309 images.

- **PCSX2's names** are `<texture hash>-<CLUT hash>-<bits>`: the bits are TEX0's PSM (6 bits), TW and TH (4 each) - the
  game texture's size (0x5dd4: PSMT4 128x128; 0x2653: PSMT8 512x512). The probe is the image box-averaged to exactly that
  size, also when the image has another shape (1024x512 for a 512x512 loading screen; the shown image is then stretched
  to the texture's shape, as the runtime wants one scale for both sides).
- **PCSX2 keeps the GS's alpha** (128 opaque, its images go up to 128 - one to 166): converting it like a PPSSPP pack's
  halved it and nothing matched.
- **Where**: in a frame without 3D every textured 2D draw may take a pack image (the pause menu draws its text and
  frames depth-tested at the far plane, which the HUD-only condition left out), and the frame waits for the match (up
  to a second; ~30 ms once the pack is read, which now starts when the option is switched on): a loading screen draws
  its picture once and then loads with the frame standing still, so a later match never showed.
- **What matched** (2026-11-17, 1080p): the loading screens - the PSP pack's (same drawings as the PS2's: difference 15),
  the pause menu's backdrop, map, title font (Pricedown), its arrows and the HUD's numbers, health bar, radar centre and
  north from the frontend pack; fonts and the rest of the HUD from v2.1 as before. Not matched: the controller drawing
  on the Controls page (best 127), a few 64x64 / 16x16 icons.
- **Not used**: GTA LCS HD's 3D world folders (Buildings, Vehicles, Signs, World, Props, Pedestrians, Particles; skipped
  by the tool) - the world is drawn natively from the game's models, another path; and its "Alt" variants.

### Menus and loading screens (2026-11-17)

The user asked for the loading screens and menus to fill a 16:9 picture "like the game", the pictures enlarged and
cropped. Display: **Wide menus and loading screens** (`display.fill_2d`, off; `LCS_FILL_2D`; `gs_hw.cpp`
`gsHwSetFill2d`):

- **The shape.** Frames without 3D were shown at 4:3 between bars (`decideShape`, the 3D history). With the option they
  stay wide: their 2D is squeezed into its 4:3 shape in the middle as during play (far-plane 2D not covering the
  width), full-width draws reach the edges.
- **The pictures.** A loading screen is one 512x512 texture drawn at y -77..523 (the game crops it already), with the
  "Grand Theft Auto" logo painted into it; the pause menu's backdrop the same (-75..522, 256x256). A textured draw
  covering the whole 640 x 448 in a frame without 3D is enlarged in height by the widening, so it keeps its shape across
  the full width; about y 336 (three quarters down), not the middle.
- **The progress bar** (untextured, x 113..248, y 392..410, no scissor) belongs under the logo: drawn after such a
  picture without a scissor of its own it takes the same enlargement instead of the squeeze (squeezed it lay over the
  enlarged logo; enlarged about the middle it went below the screen - hence the pivot). The pause menu's draws are
  scissored to x 80..558, so they keep their 4:3 shape over the enlarged backdrop.
- **Changing page** the pause menu draws its text without that scissor for a few frames; the first rule (any
  unscissored draw follows) enlarged and stretched it with the backdrop - the user saw the menu "double" at each page
  change (found in a recording of their play, then 20 screenshots a second while changing page). Now only untextured
  draws follow, and only until something textured is drawn after the picture (the menu's text and icons; a loading
  screen draws nothing textured after its picture).
- **Zoomed further** (the user's next screenshot): the map's scissor opens to x 0..637 (y 0..367 still) while its dark
  box keeps the menu's x 80..558 - the PS2's own seam, a strip of unshaded map left of x 80. Full width now needs the
  whole height of scissor too (the map stays with the menu), and with the option an untextured draw reaching far past
  the menu's scissor gets the screen's (the box covers what the map covers).
- **The map zoomed in** (the user's screenshot, 2026-11-17): the map is one 512x512 picture drawn larger than the
  screen (x -750..449 and further) and clipped to the menu's x 80..558, with a dark box over the islands not yet open
  (untextured, alpha 0x6e). Once the picture spanned the width it counted as full-width - stretched, and enlarged as a
  backdrop - while the box was squeezed into 4:3: the two no longer matched. Full width now also needs a scissor
  covering the screen (`fullWidth` in `recordPrimitive`), so whatever the menu clips to its area keeps the 4:3 shape
  with it: the map, its box and its blips together, as on the PS2. Also true without the option.
- Found with the F12 draw list (`PS2X_HW_DUMP_KEY=1`) on the first loading screen and the pause menu's Controls page.
- Off, as before: a loading screen at 4:3 between bars; LCS's pause menu shows wide with its backdrop squeezed into
  the middle (the menu primitives are not named by a classifier here, so no switch to 4:3).

### HUD (2026-11-16)

The user reported the HUD and radar still at 4:3 in full screen, and the weapon icon out of place.

Display > HUD **Screen edges** now works on LCS. It uses VCS's `vcs_hud.cpp`, which records the HUD's 2D draws,
groups them into elements, anchors each to the edge it is near, and draws them on the native HUD layer. The module's
addresses became a `vcs::HudLayout` (`setHudLayout`), and LCS's are set in `lcs_overrides.cpp` (`LCS_HUD=0`: off).

| Routine | LCS | VCS | How it was found |
|---|---|---|---|
| RwIm2DRenderPrimitive | **0x2B1A70** | 0x2FBE08 | xmatch, unique |
| its indexed form | **0x2B1AD0** | 0x2FBE68 | xmatch, unique |
| VIF1 display-list kick | **0x212810** | 0x2723E8 | xmatch, unique; hooked to end the HUD context and anchor the frame's elements |
| CHud::Draw | **0x23F438** | | data: it calls the money (0x245730, "$%08d") and the clock (0x2457B0, "%02d:%02d"); called from the 2D pass **0x1F6338** |
| RwRenderStateSet | **0x144B58** | 0x175198 | the most-called function with a0 = 6 (ZTESTENABLE); the same code as VCS's, its jump table elsewhere |
| rect fill | **0x3219C0** | 0x3E0B10 | xmatch |

What the port does:

- **The weapon icon.** With "Keep 4:3", the icon sat apart from the cluster: it is drawn at its own z, outside the
  renderer's HUD plane (VCS's old bug, game-internals 6f). The HUD context now moves it onto the plane, so it is in
  place in every HUD mode.
- **The anchors.** The coordinates are 640x448 as VCS's. Traced: the clock / health / money / weapon cluster (x 480..626)
  goes to the right edge, the radar (26..126) to the left. The zone name stays on the right, and the pause menu is
  untouched (it is drawn outside CHud::Draw).
- **The scope mask.** The 2D pass draws two black rects through the rect fill on each of its two scope branches
  (returns 0x1F64B0 / 0x1F64E0 and 0x1F6520 / 0x1F6550). These are the PSP's bars, above and below the 480x272 screen,
  so they draw nothing. The mask sprite covers the whole 4:3 picture, so the world showed beside it. In widescreen the
  two rects become the side strips (`maskFromBars`).
  - Their corners are 2 units off the screen. On its corners they shared vertex positions with the mask sprite, and
    the renderer, which knows HUD vertices by position, squeezed half of each bar into a slant.
- **Not hooked:** the radar / font routines (the radar and centred text are known by position only), the menu and the
  loading screen (drawn as before).
- **A rule that was dropped.** Leaving draws half the screen wide or more out of the grouping split the scope's
  mask pieces to different edges. In a scope the cluster stays with the mask, in the middle.

**Checked** at 16:9, 1920x1080, with Screen edges: on foot, aiming, the sniper's scope (black to the edges), the
rocket launcher, the pause menu, getting into a car. With Keep 4:3: the icon in the cluster.

**The radar and subtitles moving** (2026-12-05, the user: "sometimes the radar goes to the middle and the subtitles
move too"). The radar and centred text were known by position only, so the grouping (boxes closer than 12 px merge)
put a long subtitle line and the radar beside it (x 26..122, y 332..431; subtitles at y 364..387) into one element:
its centre decided whether both went to the left edge (the text moved) or the middle (the radar moved). And some lines
the game centres right of the middle, in a rect that clears the 4:3 radar - "The Portland Chainsaw Masquerade" at
x 226..525 - went to the right edge. Traced with `VCS_TRACE_IM2D_STACK=1` (the callers of each Im2D call):
- The radar has no routine of its own to hook: CHud::Draw draws it itself, calls 0x241E64 (the map, 0x115AE0) to
  0x241FA8 (0x118380), with the ring at 0x241F60 and the blips at 0x241F70. A draw with one of those return addresses
  on the guest stack (`HudLayout::radarCallLo/Hi` 0x241E68..0x241FB0) is the radar: apart, at the left edge.
- Text goes through the font's buffer, one Im2D call a line, returning to 0x320CF8 (`HudLayout::textBatch`; called
  from 0x166A40 in the 2D pass). A line from there that crosses the middle of the screen with its centre within 80 px
  of it is centred text: apart, in the middle - and with Screen edges moved to the exact middle (its vertices, int16
  x at +8), as VCS's font hook does. Keep 4:3 draws it where the game put it. Lines aligned to a side do not cross the
  middle and are grouped as before.
- Checked at 16:9 with Screen edges: a free-roam PRINT_NOW of VIC7 ("The Portland Chainsaw Masquerade") beside the
  radar - before, the line at x 226..525 anchored right; now x 170..469, centred, the radar its own left elements.
- **The ammo count and a mission bar's label at the left edge** (2026-12-11, the user's screenshot in a mission: "140-30"
  away from the weapon icon, "Leone" away from its bar): with a subtitle up, the text flushed after it was taken for
  the radar - the stack scan found the radar's return addresses still in the callers' frames - and anchored left.
  Reproduced hidden (16:9, Screen edges, the SMG, a PRINT_NOW): the ammo at x 563..599 traced `part 1` (radar).
  Now the font's batch (return 0x320CF8) is never the radar (LCS's radar draws no text), and anything the stack scan
  marks as radar wholly right of x 420 is not it either (the map tiles reach x 410). After: the ammo joins the
  clock / weapon / money cluster (`part 0 -> right`), the help box left, the subtitle centred.


## Picture sharpness (2026-11-15, to look at again later)

The user finds the picture blurry. Checked with crops of the same spot at 1x / 2x / 3x and in the user's own 1440p
screenshots: the internal resolution applies (targets at the window's size with 8x MSAA; geometry edges antialiased and
much finer than at 1x); not the cause - the native post effects, the PCRTC (one circuit shown), the frame copy (1:1),
the mip levels, anisotropic filtering, point filtering (no game texture is point-filtered: all bilinear). What stays
soft / blocky is the textures: LCS's are tiny (a PSP game). Three options were tried on 2026-11-15 - a contrast-adaptive
sharpening pass, a motion blur setting and texture upscaling at creation (xBR corner rule + bilinear, 2x / 4x) - and
taken out again at the user's request (they did not help enough, and the game stuttered in the user's play-through:
the upscaling adds decode time when textures stream in). The commits stay in the history (reverted) to start from.
What would really change it is replacement textures.

**Found (2026-11-15, the user: an emulator's upscaling looks sharp, no patches):** two mistakes of method first - the
hidden test window is 960x672 and the runtime composes the shown picture at the window's size, so 2560x1440 captures
had been upscaled from it (`PS2X_HIDDEN_WINDOW=2560x1440` for real comparisons). Then, with that: LCS's **trails**
effect (the runtime's native trails, the same as VCS's: downsample the frame into a 512-wide buffer, blend it back
through warped strips, add it tinted) is what softens the whole picture - `PS2X_HW_SKIP_TRAILS=1` gives a sharp
picture; the effect run as recorded (`PS2X_HW_POSTFX=bc`) is as soft as the native one. The softening is the warped
blend-back itself, not only the buffer's 512-wide resolution (now scaled with the frame, `PS2X_HW_TRAILS_SCALE`).
Graphics > **PS2 blur filter** (`display.ps2_blur`, `LCS_PS2_BLUR`; on by default, the original): off leaves the
blend-back out and keeps the tint - sharp, with the game's colours.

### Sharp HUD (2026-11-17)

The user asked for a better-looking HUD. At 1440p the clock, money, ammo, weapon icon and the radar's map and blips are
blurred: they are a PSP game's tiny textures (64x16 .. 256x256) stretched 3-4 times; the bars and the radar's ring are
shapes, already sharp.

Graphics > **Sharp HUD** (`display.hud_sharp`, off; `LCS_HUD_SHARP`): the native HUD layer draws those textures from
copies made 4x larger by **xBR** (runtime `gsHwSetHudUpscale`, `hudxbr::`):
- **The upscale.** xBR's level-1 rule, 2x twice: a texel becomes 2x2; a corner with an edge through it takes the mean
  of the texel and its nearer neighbour (smooth diagonals and curves), every other new texel is the texel itself (sharp
  edges). The Texture upscaling tried on 2026-11-15 (reverted) filled those with bilinear, which is no sharper than the
  original filtered.
- **Where.** Only draws of the HUD layer (`LayerTarget::hud`) from a game texture: the first time, the texture is read
  back from the GPU (`readTexture`, small) and upscaled on a helper thread (`std::async`); until it is ready, a frame
  or two, the original is drawn. The copies are dropped with their texture (TexDelete) and when the setting changes.
- **Sampling.** `gs_draw.hlsl` `sampleUpscaled` (linear mode 5, the full shader): bilinear at the copy's own texels,
  the game texture's wrap / clamp scaled by k - REGION_CLAMP keeps a font or icon cell's own texels, as `appendHudDraw`
  wants.

Measured (optimised build, 2560x1440, a drive across 8 districts): 60 fps with it on and off alike, render 0.1-0.8 ms
both. 34 copies made on the way (the radar's map tiles, 128x128, come as he moves), each ready ~10 ms after it was
first needed. Made on the render thread at first, they had cost ~5 ms a tile and ~25 ms for a 256x256: hitches -
hence the helper thread.

Checked: crops at 2560x1440 off / on (the clock, money, ammo, the AK's icon, the radar's map and its N): the edges and
outlines sharp, no texels of the next atlas cell along the quads' edges.

### HUD texture pack (2026-11-17)

The user gave a high-resolution interface made for PPSSPP ("GTA LCS HD+ Interface v2.1", x256: the PSP version
ULES00151) and asked for all of it, the weapon icons black and white (its "Original Icons"). Graphics > **HD HUD
textures** (`display.hud_pack`, off; `LCS_HUD_PACK`) draws from its images after `python tools/hud_pack.py install
<the pack's folder>` (into `<data>/hud_pack`; `status`, `remove`; `--icons pack` the coloured icons, `--no-maps`).

- **Why by content.** The pack names its images through PPSSPP's table of the PSP's texture hashes, unrelated to this
  game. And this game's texture keys are not the picture alone: the health bar's two pictures came with 64 keys in one
  session. So each texture is matched by content the first time it is drawn (`gs_hw.cpp` `hudpack::`), on a helper
  thread, against the pack's probes of its own size (each image box-averaged by 2, 4 and 8).
- **Alpha.** The PS2's full opacity is 128 (the GS doubles it), the pack's 255: `install` converts the images to the
  PS2's scale. Unconverted, every match was off by it and blending would take them as twice opaque.
- **The rule** (21 pairs checked by eye, 2026-11-17): the colour difference over the texels either picture shows (a
  mostly empty texture - a radar tile of sea - averaged over all its texels took the rocket launcher's sight) under 110,
  and `alike`: the alpha's and the brightness's correlation each at least 0.65 where it can be measured. The right
  pairs scored 0.72..0.99, the wrong ones at most 0.61 on the side that tells them apart - a particle's glow taken for
  a radar icon, the moon for a radio logo, an X for the N, a loading screen for the memory card's, two dark menu
  backgrounds (difference 7.6, the drawing's correlation -0.26: an exception for near-identical colours let it in and
  was taken out). Colour difference alone had ranked wrong pairs above right fonts.
- **Map tiles by structure.** The pack redraws the radar in the PSP's style (black roads with white edges, planes at
  the airport); the colours differ, the roads and coasts do not: the brightness's correlation at 32x32 where both have
  land, 0.80..0.94 for the right tile against at most 0.57 for the next over the 26 dumped radar tiles; a tile needs
  0.7 and 0.2 over the next. Tiles of open sea (no land) are not in the pack: they stay as they were.
- **Where.** The HUD layer's draws, and with the pack any other 2D draw: not the native world's, no depth test. Without
  that condition (`PS2X_HUD_PACK_ANY=1`, diagnosis) the pause menu's titles (Pricedown) and a few of its pieces matched
  too, but 459 textures were read back and compared in one session - the 3D models' among them - for nothing visible:
  the pause menu's text is drawn sharp already and its map is not the radar's tiles.
- **What does not apply.** The pack's loading screens, menu backgrounds and its PSP-only pictures (PSP_Left ...) are
  the PSP version's art, which the PS2's screens are not: nothing of the PS2's matches them, so they stay the PS2's.
- **Found with** `PS2X_HUD_DUMP=<dir>` (each texture the HUD / 2D draws read, once, raw) over play with every weapon:
  132 textures - 26 radar tiles 128x128, the HUD's numbers 128x64, the fonts 256x256, the bars 64x16, the icons 64x64,
  the radar's blip and N 16x16. `PS2X_HUD_PACK_LIMIT` overrides the difference's bound (calibration).

Checked (2560x1440, the user's graphics settings): the numbers (Text/HUD_Numbers), the fonts (Main_Text, Street_Text),
health and armour with their outline, the AK's and fists' icons (Original Icons), the radar's ring, centre and N, a
radar tile (Map_G3, by structure); every wrong candidate of the calibration run rejected.

## Mouse camera (2026-11-15)

The mouse turns the camera itself on foot and behind a vehicle (it was the right stick before: capped at the stick's
top speed, with the camera's easing). Found by memory diffs of TheCamera (0x43BBF0) while the right stick turned it,
and by writes the game keeps (`pokef`, which needed the frame hook below):

| TheCamera + | What |
|---|---|
| 0x260 | the active camera's mode: 4 on foot (GTA III's FOLLOWPED), 18 behind a vehicle (CAM_ON_A_STRING) |
| 0x2F4 / 0x310 | the heading (radians, 0..2 pi; left +) and its target: written together the game keeps it |
| 0x2F8 / 0x300 | the pitch (+ looks down, the camera rises; the stick reaches 1.466; a negative one kept as 2 pi - x) and its negation (the target) |
| 0x308 | FOV (70) |

The fields are inside a CCam: three of them (GTA III's `Cams[3]`) at TheCamera + 0x260 / 0x510 / 0x7C0 (stride
0x2B0), the active one's index a byte at TheCamera + 0x50; offsets above minus 0x260 (mode +0, heading +0x94 / +0xB0,
pitch +0x98 / +0xA0). `vcs::input::GameLayout::direct*` (`vcs_input.cpp`, `directCamera` = TheCamera): in modes 4 / 18
the mouse adds to both of each pair, on frames the game ran; Keyboard > Mouse sensitivity / Car camera sensitivity /
invert apply. The game clamps the pitch itself (on foot it will not look up past ~-0.07). Measured (`VCS_MOUSE_LOG=1`):
the view is at the new heading within a frame (the stick path took ~400 ms to reach a fraction of it).

Then (the user: "it goes back to one position, on foot and in the car, and sometimes looks down while driving"): the
game's own following turns the heading back behind the player / the vehicle on every frame it is not written, and the
pitch target written once stayed. The direct camera now keeps its own heading and pitch (taken from the game when the
mode or the active CCam changes - cutscenes, getting in / out) and writes them on every frame the game runs in modes
4 / 18; the pitch kept in the game's range (on foot it looks up to -0.07, the stick's 1.466 down; in a vehicle
-0.07..1.30). Measured at 60 fps: after a turn, 2.4 s of walking or driving leave the view within 1.5 degrees of where
the mouse put it.

Then (the user: small hitches when the mouse moves fast with the camera far, the car camera shaking and not looking
up, a limit looking up on foot): the game's own following, smoothing, terrain pitch and limits still ran on the
written angles. **The camera's result is replaced** now: `CCamera::Process` (0x28FAC8) takes the active CCam as
TheCamera + 0x220 + ActiveCam * 0x2B0 (ActiveCam the byte at TheCamera + 0x10C - not +0x50 as first assumed, which
only worked while it was 0), calls `CCam::Process` 0x27A380 and right after 0x287020 with the same CCam, then builds
the matrix / frustum from its Front (+0x1C0), Source (+0x1D0, a copy at +0x1E0) and Up (+0x1F0). A hook on 0x287020
(before the original; `LCS_CAMERA_RESULT=0` off) has `vcs::input::directCameraResult` replace those: the point the
game looked at (on its line of sight, as far along as the player / vehicle), the game's distance (its zoom), the
mouse's heading and pitch; the camera stands at a pitch of at least 0.08 so looking up tilts the view instead of
putting the camera under the ground (it did, behind a car). Measured: walking / driving after a turn the view stays
exactly where the mouse put it; it looks up to 26 degrees on foot and in a car.

Then (the user: looking up felt unnatural, the camera shook on bikes at some angles): the camera orbits at the full
pitch now, always looking at the pivot, as the PC games do. Where it would go under the ground (on foot: the ped's
centre - 0.7) it **moves in** towards Toni, down to 0.6. Behind a vehicle, moving in put it inside the car, so it
stays at its distance and stops on the ground (centre - 0.2) looking up. The pivot is the entity's position plus the
game's offset to the point it looked at. That offset and the distance are eased with a 0.2 s time constant (reset on a
new mode / CCam / entity), because the bike camera's lean and bumps came straight through. Limits: up to 0.80 rad on
foot, 0.50 in a vehicle (more and the car leaves the picture). Measured: 40 degrees up on foot with Toni framed from
below; in the car the camera stays outside.

Next round (the user: turning felt like a smooth, trailing move; in a car it should look up like on foot): the offset
across the ground turns with the view, so easing it made the camera trail the mouse. Only the height and the distance
are eased now. Behind a vehicle the camera moves in like on foot (ground: centre - 0.4), but no closer than half its
distance, then it stays on the ground. The vehicle limit is 0.80 like on foot; the car is seen from below, outside it.

Compared with VCS's mouse camera (the user: make it feel like VCS's; a limit at walls and looking up, the car seen
from inside). VCS turns the game's own camera, so the game keeps its collision, and behind a car it goes back behind
the vehicle after Keyboard > Car camera return (`vcs_carcam.cpp`). LCS's direct camera does both now:
- **The return:** in a vehicle, the camera eases back to the nose's heading once the mouse has been still for that
  long, on game time: 0.6 s easing, at most 2 rad/s. The pitch goes back to the one taken from the game when the mode
  started. The camera then keeps following the nose until the mouse turns it. The vehicle's forward is at +0x10 of
  its matrix (checked: after the return the view matched the nose to a degree).
- **The world:** the game's camera, run at the mouse's heading and pitch (they are written into its CCam), stands where
  this one does on open ground. Measured with `VCS_CAMRES_LOG=1`: on a road, the same Source to 0.05. Looking up, it
  stays at its full distance just above the ground (car z - 0.17). Where its view is blocked it rises over the obstacle
  and looks down: behind a car on a grass slope by a tree, the game's Source was 8.7 m above the car, looking 63° down,
  while ours was in the grass. So `directCameraResult` does three things:
  - it lifts this camera to the game's height when the game's is up to 0.5 m higher;
  - from 0.5 to 1.5 m higher it blends into the game's Source / Front, in 0.08 s, and back out in 0.35 s;
  - its distance follows the game's pull-in at once (0.04 s) and eases back out.

  On foot only from level down, because looking up there is deliberately low (moved in towards Toni).
  `LCS_CAMERA_GAME_BLEND=0` turns this off.
- **Vehicle limits:** looking up 0.45 rad, moving in no closer than 3/4 of the distance (closer, the car was seen from
  inside).

The user's play, recorded (a screenshot a second and the camera ten times a second while they played; the user's
report: "se están repitiendo errores"):
- **The bike shake.** On a PCJ-600 looking up at the limit, the game's camera found the ground in its way time after
  time. Its height jumped by up to 2 m between frames, and its Front went from 0.15 up to 0.94 down. The blend
  followed it, so the view's pitch shook by ±3°.
- **The fix.** The blend now runs only from level and down. Behind a vehicle the game camera's height is a floor,
  eased (0.3 s up, 0.6 s down) and never above the pivot + 1.5 m. A lifted camera keeps looking at the point at its
  distance ahead, so it tilts down by just the lift's angle.
- **Checked.** On flat ground it still looks 24° up. On the grass slope it stays above the grass, the car at the
  bottom of the picture: before, it was inside the hill.

Then (the user: on foot and driving the mouse camera "moves too much", it does not keep a fixed place as with a
gamepad). The camera was measured with the mouse still, driving through the park. It had taken the game's look-at point
and distance as they came each frame. Now:
- **Look-at point:** the entity's x / y (the game's look-at point is over the entity: < 0.1 m across, noise), at the
  entity's height eased (0.15 s in a vehicle, 0.08 s on foot) plus the game's height offset (eased over 0.3 s).
- **Distance:** eased over 0.4 s, and quickly (0.05 s) only when the game's camera comes in by a quarter or more.
- **Measured** in the hook, every frame (`VCS_CAMRES_LOG=2`; `LCS_CAMERA_GAME_BLEND=0` for the orbit alone): the car's
  height jumped 0.10 m a frame on the grass, and the camera's distance to it changed by 0.008 m a frame.
- **Measuring from outside:** sampling TheCamera and the entity through the control channel is not a frame-exact pair.
  Its "wobble" of 0.1 m and more is partly that, so judge frame-to-frame motion from the log.
- **What still moves the most:** the blend into the game's camera where its view is blocked. It rises over the
  obstacle like GTA III's camera; the PC games move in instead (to do).

Then (the user: the foot camera is perfect - leave it; the vehicle camera is not free yet, shakes in some positions,
and does not move as smoothly as on foot). Found by turning the vehicle camera 360 degrees at three pitches, standing
and driving, and logging every frame (`camsweep`; `VCS_CAMRES_LOG=2`). The vehicle path still had what the foot path
does not:
- **The floor.** Behind a vehicle the game camera's height was used as a floor. Looking up, the game's camera (asked
  for the same pitch) kept finding the ground in its way, and its height went from -0.2 to +2.9 m, so this one floated
  with it. Now the floor is gone. The game's camera is given at most its own limit looking up (-0.07, in `readPad`),
  so it never fights the ground.
- **Getting in.** The eased height started from a stale value, and the camera dived 30 m under the ground for 5
  frames. A jump of more than 2 m is now taken at once.
- **The return behind the vehicle.** It moved the camera by itself. Keyboard > Car camera return now defaults to
  Never on LCS.
- **Who has the camera (GitHub #4, 2026-12-02).** The mouse camera wrote its heading every frame whether the mouse
  moved or not, so with a gamepad or the keyboard alone the camera never turned with Toni or the car. A Fedora player
  found the game unplayable. Measured from the player's card with no mouse: walking turned 90 degrees and the camera
  stayed; driving, the car turned 141 degrees and the camera stayed. Now the mouse has the camera
  (`DirectCamera::mouseOwns`) from its first movement (more than 2 counts) until the right stick, the camera keys or
  the gamepad are used. Until then the game's own camera follows as on the PS2. When the mouse moves again, it takes
  the game's view back where it is, so neither hand-over jumps. After the change, with no mouse: walking, the camera
  ends behind him (5.854 against facing 5.859); driving, it follows the car. With the mouse it holds as before: the
  car turned 1.5 rad and the camera stayed within 0.5. The camera keys turn at the game's own speed now (2.3 rad in
  1.5 s, from 0.17).
- **Result:** frames with a jolt over the sweep went from 183 to 94. The rest are the test's own pitch steps and the
  eased zoom when the game's distance changes (4.5 to 9.4 m on driving off).

Then (the user: the shake comes when looking up or down and centring the camera again while driving). Found with
`camcenter`, which tilts the view down and back, then up and back, in small mouse steps while driving, logging every
frame:
- **Moving in looking up.** Just past level, moving the camera in so it stays above the ground changed the distance
  by 1-2 m for each mouse step (9.6 <-> 7.2 m). Behind a vehicle it now keeps its distance and stays on the ground.
- **The eased height on a slope.** Driving down a slope, the eased height lagged by up to 2 m, then snapped (a 1.5 m
  jolt). Now it never lags by more than 0.3 m.
- **The blocked test.** It is now the excess of the game camera's pitch over the pitch it was given. The game writes
  the pitch it ended at back into its alpha, so the given one (`max(alpha, -0.07)`) is used. It is 0 on open road,
  even looking up, and 1.11 rad on the blocked grass slope. The old test (its height against this one's) fired looking
  down with nothing in the way, because the two cameras orbit differently there. Unblocked looking down, the game's
  camera looks less steeply than asked (0.5 rad for 1.1): a negative excess, never a blend.
- **The blend behind a vehicle** goes in and out over 0.25 s.
- **Result:** on open road, jolts beyond the mouse's own movement went from 42 to 4, the worst 0.07 m (was 2.4 m). In
  the blocked spot the view is the game's own camera, which moves as with a gamepad. The foot camera is unchanged
  (checked: `camfree` gives the same numbers).

The user's ride, recorded frame by frame (`VCS_CAMRES_LOG=2` under the watch; 7370 frames, mostly on a PCJ-600),
found the shake that was left:
- **The bike camera's own pitch.** On a bike the game's camera looks ~0.3 rad steeper than the pitch it is given,
  with nothing in the way. Its pitch alternates 0.33 <-> 0.38 from frame to frame.
- **The false blocked view.** At the 0.15 rad threshold the camera was half on the game's camera in 70% of the frames,
  and its height went up and down 0.2 m a frame.
- **The fix.** The blocked test starts at 0.6 rad, against an excess eased over 0.15 s: the ride's spikes over 0.6
  lasted 1 - 6 frames, while a blocked view is ~1.1 rad and lasts. When it does blend, the game's camera is taken
  eased (0.12 s, relative to the vehicle).
- **Checked.** The grass slope still goes over to the game's camera. On the `camcenter` run this camera's own jolts are
  9; the rest happen where the view is the game's camera (the car stuck by the tree).

A second recorded ride (6116 frames, a bike, looking up at the limit) showed one more case.
- **What it was.** Every ~1.8 s the game's camera jumped to 7 m above the bike on every other frame, for about a
  second. The excess ran in single-frame spikes to 1.4: 128 runs of 1 frame, at most 3. Their eased average passed
  0.6, so the blend went to 0.4 and the camera bounced 2 - 3 m up each time, then sank back. Height shake otherwise:
  5 frames in the whole ride.
- **The fix.** The excess must stay past 0.6 frame after frame for 0.25 s before anything blends.
- **Checked.** The ride's recorded excess, replayed through the new rule, blends on 0 of its 6116 frames. The grass
  slope still goes over to the game's camera, and the foot camera is unchanged (`camfree`).

**Steep streets** (a third recording; the user: on steep streets the camera goes through the road looking up):
- **The cause.** The ground under the camera was taken as level at the vehicle's height (eased height - 0.4). Driving
  down a street, the road behind the vehicle is higher than that.
- **Measured** from the recording (the slope from the vehicle's track over 10 frames): in 184 of 4763 vehicle frames
  the camera was under the sloped road, up to 1.08 m. That was 6 - 7 m behind the vehicle on slopes of -0.1 to -0.2,
  looking up.
- **The fix.** The vehicle lies on the road, so its slope along its nose (forward at +0x10: rise over run, eased over
  0.2 s, within +-0.8) gives the road's height where the camera stands. Across the road it is taken as level, so a
  bike's lean does not count.
- **Only ever up.** Next the user saw the opposite on streets going up. Behind a vehicle driving up a street, the road
  at the camera is lower, and following it down put the camera into the road that rises between it and the vehicle.
  The slope now only ever raises the ground over the level one (as before the fix, uphill was fine).

**Looking up from level jumped in (GitHub #7, 2026-12-13;** the report: "the free vehicle camera looks kind of weird
when you move the mouse upward"). Found with a slow upward sweep (`mouse vel 0 -0.6`, every frame logged with
`VCS_CAMRES_LOG=2`), parked and driving:
- **On a flat road** (the Callahan Bridge) nothing jumps. The camera orbits down for the first ~0.1 rad, stops on the
  ground (eased height - 0.4), and from there only the view tilts.
- **By a bank or a hill behind the vehicle** (the park by the save), just past level (pitch -0.02) the game's camera,
  given that pitch, found the ground and came in from 8.8 to 4.2 m at once. This camera's distance follows a pull-in
  like that within 0.05 s (meant for walls), so it came in 4 m in ~10 frames: 0.38 m a frame, then 5 m from the car.
- **The fix.** The game's camera behind a vehicle is given at most level (`carGameAlphaMin`, 0; was -0.07,
  `LCS_CAR_GAME_ALPHA_MIN=-0.07` brings that back), so looking up does not pull it in. Alone, that left this camera at
  8.8 m inside the rising grass. The foot camera's line test (`lcs_camwall`) now runs behind a vehicle too:
  - the line goes from the pivot to 0.3 m above where the camera stands, so the road under it is not a hit;
  - the camera comes in no nearer than 0.45 of the way;
  - it moves in over 0.1 s and back out over 0.35 s (taken at once, as on foot, it moved 3 m in one frame).

  `LCS_CAR_CAMERA_CLEAR=0` turns the line test off.
- **Checked.** The same sweep by the bank: at most 0.1 m a frame, the distance 8.8 m throughout, above the grass with
  the car in the picture. The bridge is unchanged (no hits there).
- **The jump the user meant** (their answer: "it is not the position, it is the movement with the mouse looking up:
  not linear, a jump"). It happens on a flat road too.
  - **Before:** in the bridge sweep, the car's place in the picture held still while the camera orbited down, until
    5.6° up. In the frame the camera met its floor, the car went from still to sliding down the picture at the
    mouse's full rate (0 -> 0.115° a frame): the motion changed from an orbit to a tilt in place.
  - **The fix:** the floor is now a smooth maximum (softplus, width 0.4 m; `LCS_CAR_GROUND_SOFT`, 0 the hard floor).
  - **Measured:** the car's slide now builds up over ~12° of mouse (0.11 -> 0.56° per 6 frames). At level the camera
    stands ~5 cm higher than before.
- **Near the limit** (the user: the jump is felt "approaching the limit, and only in a vehicle"). The vehicle's range
  up is short (0.45 rad), so a hand's sweep reached the hard stop at full speed. The tilt up now shrinks over the
  last 0.15 rad (`LCS_CAR_LIMIT_SOFT`, 0 the hard stop); down it is whole.
  - **Measured:** in the bridge sweep the view slows from 0.115° a frame to nothing over ~1.5 s instead of stopping
    in a frame.
  - **Tried and dropped:** coming in towards the vehicle near the limit, as on foot. The camera is about level with
    the vehicle there, so it rose only 2° in the picture and grew.
- **Still to do.** Looking up, the car sits at the bottom edge of the picture, because the view keeps the mouse's pitch
  once the camera is on the ground. Other vehicles are not in the line test, so the camera can still go into a car
  parked behind.

Not yet: the game's camera collision
(walls) works on its own camera, not this one - only its distance carries over.

The first version (commit f683527) never ran in play: it read the camera through `GameLayout::theCamera`, which LCS
leaves 0 to keep VCS's camera code off, so it read address 0x260 (mode 0) and the mouse stayed the stick - the user
felt no difference. Its test had passed by the stick path's own turning.

**The frame hook** (`lcs_overrides.cpp` `frameBoundary`, on the limiter 0x2B5400 - VCS's markFrameKick): the rig's
game-thread jobs run there, so the control channel's `poke` / `pokef` / `dump` / `scm` work on LCS now (they never
ran: their jobs waited for VCS's frame kick); the hold while the window is in the background too.

## Mouse aim (2026-11-16)

**First attempt, reverted** (commits f246419 / de7ead8, reverted by 4171abc / dfdd611). LCS still holds GTA Vice City
PC's mouse aim, switched off: CCam::Using3rdPersonMouseCam 0x286F88 and the switch CCamera::m_bUseMouse3rdPerson at
0x3D6C98, cleared every frame by the menu manager at 0x34B160. Switching it on gave VC PC's firing turn and strafing.
- **The user's verdict:** "totally broken": the shots did not match, walking animations broke. Every movement went
  through VC PC's strafe velocity code (FUN_001D5830: `(lock-on cam || mouse cam) && player && state in
  {0,1,8,9,0x10,0x11,0x16,0x29}`), which slides the walk, and LCS has no strafe anims for that.
- **Not used now.** The patch is gone.

**Not portable from VCS.** VCS's free aim is the game's own: R1 + L3, a lock-on to an invisible dummy object.
- **The button.** In LCS the only code that reads the free-aim button (FUN_00172730: L3, or +0x26 in control
  config 4) is a script opcode (in FUN_0024DD28); the pad's L3 (+0x30 of CPad) is otherwise read only by
  GetLookBehindForPed (0x171478).
- **The help text.** HELP42 ("while aiming press L3 for free aim") exists in the GXT.
- **The mechanism.** None of VCS's free-aim functions (start 0x2394D8, update 0x2343E0, end 0x23ADC0) match by code.

**What the aim is built on** (found by decompiling the ped code, then tested one field at a time with
`LCS_AIMTEST`-style probes):
- **CPed's aim fields.** The 64-bit flags at **+0x190**: bit 35 AIM_GUN's, **bit 36 the head's look**, **bit 39
  aiming the gun**, bit 40 restoring it. **+0x34C** is the state (1 idle, 0x10 attack, 0x11 fight, 0x16 AIM_GUN,
  0x2 look entity). **+0x6E4** is the look / aim angle and +0x6F4 its timer. **+0x6E0** is the look target,
  **+0x530** m_pPointGunAt, **+0xC78** the player's aim pitch (+ down). +0x4E0 / +0x4E4 are the heading now /
  wanted (atan2(-x, y) of the forward vector).
- **The functions.** SetLookFlag(angle) 0x1D4D60 writes the angle and bit 39 (it is VC's SetAimFlag(float));
  SetLookFlag(entity) 0x1D4850 sets bit 36; SetAimFlag(entity) 0x1D4E28 writes +0x6E0 / +0x530.
- **What runs them.** The ped update (0x1DA5B8..) runs AimGun **0x1D4F58** on bit 39: PedIK::PointGunInDirection
  (0x270730) at the angle / pitch, or at m_pPointGunAt. It runs RestoreGunPosition 0x1D50E8 on bit 40, and the
  head's Look 0x1D4A08 on bit 36.
- **Why the arm did not rise.** The IK only turns an arm that is in the weapon's aim anim. **CPed::SetPointGunAt
  0x1BA618** blends that anim (0xC9, speed 0, blend 8), sets state 0x16 and bit 35 - **with a null entity too**: the
  pose with no target. Measured: bit 39 + angle alone, or state 0x16 written, left the arm down; SetPointGunAt(ped, 0)
  raised it.

`src/game/lcs_mouseaim.cpp` (Keyboard > **Free aim**, `mouse.aim`, on; keyboard / mouse only; `LCS_MOUSE_AIM=0` off):
- **Entering.** With the right mouse button (R1's binding) held and a gun in hand, on foot, in the follow camera:
  the first frame chains `SetPointGunAt(ped, 0)` as a guest tail call from the frame hook (pc / a0 / a1, returning
  to the limiter's caller; the limiter is skipped that one frame).
- **Each frame.** It writes the camera's heading into +0x6E4 and his heading, the camera's pitch into +0xC78 (sign
  checked: +down), and sets bit 39 / clears bit 40. R1 goes nowhere (no lock-on) and the left stick is centred: he
  stands (no strafe anims).
- **Leaving.** **CPed::ClearPointGunAt 0x1BAA70** (ped) is chained, the game's own way out of a target. It clears the
  look / aim flags (0x1D4930, 0x1D4ED8) and bit 35, and takes state 0x16 or 0x10 to 1 (0x1D3CF0). It also fades out the
  weapon's aim anim: 0xC9, or 0xCA for the weapons with flag 0x20000, blend delta -4. The first version only wrote
  the flags and the state, which left that anim held at speed 0 now and then: Toni frozen in the aim pose after letting
  go, seen by the user with the micro SMG. If the game puts him back to idle (hit, reload), SetPointGunAt is chained
  again after 0.3 s.
- **Shots.** The instant-hit shot (line test 0x2B0BD0, return 0x2A59BC) is tested down the camera's ray through the
  middle of the picture, from the ray's point nearest the gun. The shotgun's pellets (return 0x2A93E4) keep their
  direction, moved onto the ray. The start vector is at 0x7FF00 (EE kernel RAM above the runtime's heap / pools,
  zero in play).
- **The camera and the circle.** The direct camera goes over the right shoulder while aiming: 0.6 m right, 0.12 m
  up, 30% nearer, eased 0.12 s (GameLayout::aimCameraShift). A circle with a dot is drawn in the middle (ImGui).
- **Which weapons.** Fire types 1 (instant hit) and 3 (the flame-thrower). The snipers (types 28 / 29: the target
  button opens their scope, camera mode 7) are left to the game, as are melee (0) and thrown (2) weapons.
- **Weapon info.** `*(*(0x3D9B48) + 4) + type * 0x70`: +0 the fire type, +4 the range, +0x6C flags.

**Checked** (aimlab2: the weapons cheat, each step screenshotted at 1920x1080, the state read back):
- **Aiming.** State 22 with the arm up, the camera at 3.3 m (4.6 not aiming), Toni's heading equal to the camera's
  through three 21.5-degree turns.
- **Pitch.** The arm rises looking up and falls looking down.
- **Movement and fire.** W while aiming leaves him where he stands. Firing shows the impact at the circle. Releasing
  gives state 1, the camera back, and normal walking.
- **Each weapon.** Fists / knuckles / grenades unchanged, the snipers' scope (mode 7) unchanged; the pistol, shotgun,
  SMG, rifle and flame-thrower aim.

**Running with the one-handed guns (2026-11-16, the user's report).** With the pistol and the SMGs he moves while
shooting in the original, but the mouse aim planted him.

Measured in the original (Free aim off, fire held with W, 1 s each): he runs and fires with the **pistol (17), Tec-9
(22) and MAC-10 (24)**: state 0x10 with bit 39, the arm aimed by the IK. Every other gun plants him, including the
.357, the micro SMG, the SMG, the M4, the shotguns, the M60 and the minigun. Those three guns are exactly the ones
with **flag 0x80** in the weapon info's +0x6C, VC's CANAIM_WITHARM. The flags read:

| Weapon | Type | Flags (+0x6C) |
|---|---|---|
| pistol | 17 | 0x680C0 |
| Tec-9 | 22 | 0x280C0 |
| MAC-10 | 24 | 0x280C0 |
| micro SMG / SMG | 23 / 25 | 0x28840 |
| M4 | 26 | 0x28050 |
| AK-47 | 27 | 0x28040 |

What changed for those three guns:

- **The left stick.** It is no longer centred: the game walks him in AIM_GUN (0x16) too.
- **His heading while running.** It is left to the game, which turns him where he runs. The mouse aim keeps writing
  the gun's angle / pitch, so the arm points at the circle as far as it turns.
- **His heading standing.** Standing (the stick reaches the mouse aim through `GameLayout::aimStick`), he turns to
  the camera's heading, eased over 0.08 s.

Two variants were tried:

1. **Heading kept on the camera while moving.** He slid sideways and backwards in the run anim, the look the user
   rejected in the first attempt.
2. **Heading left to the game.** This looks like the original's run and gun, and it is the one kept.

**Checked** (W / A / S / W+fire / D+fire, then stopped, per weapon):

- **Pistol, Tec-9, MAC-10.** About 3.6 m a second in every direction, firing too. The shots count down the camera's
  ray, the impact is at the circle running sideways, and he faces the camera again 0.6 s after stopping.
- **SMG and AK-47.** Planted as before.

**The detonator blocks weapon switching: the original's rule, not a bug.** After a remote grenade is thrown he
holds the detonator (type 34, slot 9). CPlayerPed::ProcessWeaponSwitch **0x34BE08** skips the whole cycle while the
weapon in hand is type 0x22, so the weapon can only be switched again once the grenade is set off. Checked in game:
cycling did nothing until the detonation, then cycled normally. The same happens with the cheat's weapon set.

**Checked** (the release fix): 9 guns (micro SMG, SMG, M4, AK, the shotgun, the combat shotgun, the pistol, the
Tec-9, the flamethrower), each let go 5 ways: plain, while firing, right after firing, while moving, and a 0.08 s
tap. All 45 ended in state 1 with the flags clear, and he walked normally right after (screenshots).

**After getting out of a vehicle (2026-11-16, the user's report: back to the classic aim until he got in and out
again).** "On foot" was the in-vehicle flag (+0x538) off **and** no vehicle at +0x534 - but +0x534 is m_pMyVehicle,
which the game keeps after he gets out (his last vehicle; FindPlayerVehicle 0x107278 reads the flag only). So after
getting out with F the mouse aim never started and the game's own lock-on aim (state 0x16) took the button. Now the flag
alone. Checked: out of a car with F, his last car still at +0x534, the aim active (before: inactive).

**The gun off to the side after getting out (2026-11-17, the user's next reports: an odd pose until the first shot;
then, after a first fix, "it got worse").** With the AK-47, aiming after getting out of a car or off a bike pointed the
gun to his side, the torso twisted and bent over; a shot put it right.

- **What drives it.** CPed::ProcessControl (0x1D6F30, at 0x1DA5B8..) runs, by the flags at +0x190 (GTA III's order:
  35 pointing the gun, 36 looking, 37 keep trying to look, 38 restoring the look, 39 aiming, 40 restoring the gun, 41
  can point the gun): the aim **0x1D4F58** if aiming, else the gun's restore 0x1D50E8; then the look 0x1D4A08 if
  looking, else its restore 0x1D4D10. The aim, with **m_pPointGunAt (+0x530) empty**, calls **PointGunInDirection
  0x270730** (the angle +0x6E4, the pitch +0xC78, CPedIK at +0x310); with an entity there, it points at that entity
  (0x270608). The result is bit 41. Both turn the torso (CPedIK +0xC / +0x10 = ped +0x31C / +0x320) with RotateTorso
  0x26FFD8, 0.14 / 0.087 rad a frame, within the limits at 0x393598 (yaw +-0.873, pitch +-0.785); a target past them
  fails (0).
- **The cause.** Getting out of a vehicle leaves **the vehicle in +0x530**. The aim then pointed at the bike / car
  behind and below him: the torso at both limits (-0.87, 0.79 off a bike, 0.38 off a car) and the gun off to the side.
  A shot sets the attack's own target. Found with the user's recorded play (`watch_aim`: the aim's state 10 times a
  second and screenshots) and a test reading +0x530 = +0x534 (his last vehicle) after getting out.
- **The fix.** The mouse aim drops a target left in +0x530 when it starts and while it aims, as the game clears its
  references: **CEntity::CleanUpOldReference(entity, &ref) 0x2B5CF8** chained, the pointer 0.
- **Also.** The pitch given is kept within the torso's limit (+-0.75): looking down steeply (with no vehicle at all)
  the IK failed the same way. A look left on (bit 36) is ended with the game's **ClearLookFlag 0x1D4930** (ClearAimFlag
  is 0x1D4ED8); SetPointGunAt sets a look of its own only with a target.
- **What was wrong first.** The first fix straightened the torso whenever bit 41 was off. The IK stepped it back toward
  the target past its limit, 0.14 rad a frame, and failed again: the torso shook between straight and the limit. That
  is what the user saw as worse.

Checked: off a PCJ-600 and out of a Kuruma, aiming before any shot: +0x530 empty, bit 41 on, the torso 0 / 0.05 (as
before getting in), the gun at his shoulder on the circle (screenshot). Looking down: the torso still at 0.75, no
shaking.

**Shotgun pellets (2026-11-16, the user's report: "the impact does not go where I aim").** `LCS_SHOT_LOG=1`
logged every line test of the player's shots. The shotguns' pellets (return 0x2A93E4) are always level: the end is
at the gun's height whatever the pitch. The game spreads them in yaw only, about his heading. The shotgun (19) has 3
pellets of 40 m, the combat shotgun and the stubby 5 of 30 m. The mouse aim had moved each pellet's start onto the
camera's ray but kept its level direction, so aiming up or down the impacts missed the circle. Each pellet now keeps
its yaw offset from the camera's heading, turned about the camera's ray: dir = cos(yaw)·F + sin(yaw)·left. Checked
in the log: the middle pellet equals the camera's forward at 3 pitches, and the outer ones keep the spread across the
picture with the same pitch.

**The scopes and the mouse (2026-11-16, the user's report: the sniper / rocket launcher views did not turn).**

Which modes:

- Mode 7 is both snipers, mode 8 the rocket launcher. 34 (M16-style) and 46 (the camera) are taken with them: these
  are the modes the weapon switch 0x34BE08 refuses to change weapons in.
- In CCam::Process (0x27A380, a switch on mode - 1), all of them run **FUN_0027D440**.
- It keeps the view's **heading at +0xF0** and its **pitch at +0xE0** (+ up, kept in -1.562 .. 1.047). It adds the
  sticks' eased speeds (+0xF4 / +0xE4) to them and builds Front / Source from them every frame. +0xD4 / +0xD8 are
  derived afterwards by the shared code.
- Both sticks move it: the left stick on the PS2, the right too.

Why the mouse did nothing:

- The mouse reached it only as the right stick, a speed that hardly moved it (`VCS_MOUSE_LOG`: 200 counts gave 0.008
  rad).
- Writing +0xD4 / +0xD8 was undone the next frame.

`vcs_input.cpp` (the `lcsScopeMode` branch) now writes +0xF0 / +0xE0 from the mouse, slower as the FOV (+0xE8)
zooms in. Checked for both snipers and the rocket launcher: 200 counts right turn the heading 0.5 rad, 150 up raise
the pitch 0.375, and it stays there with no drift.

**Wheel zoom in the scopes (2026-11-16).** In FUN_0027D440, modes 7 (snipers) and 46 (camera) zoom. The FOV at
CCam +0xE8 eases toward a zoom target at **gp - 0x10C = 0x3D6DE4** while no zoom button is held, kept in 15 (3 for the
camera) .. 70. A wheel notch up multiplies the target by 0.8, a notch down by 1.25 (VCS's steps), in
`vcs_input.cpp`'s wheel code. In those modes the wheel no longer changes weapon, as the switch refuses there anyway.
Checked: 5 notches up took 70 to 23, the limit stopped it at 15, 3 down gave 29, and the sniper stayed in hand.

**The wheel bound to the weapon cycle, the radio, the drive-by view (2026-11-17).** The user binds the wheel to L2 / R2
(up previous weapon, down next) and Z / X to L1 / R1, Q / E as L2 / R2's second keys. Their report: in a vehicle the
wheel shook the camera, no side camera for drive-bys, the scope zoomed with Space only.

- **Why.** A bound wheel turned the built-in wheel off (the radio, the scope zoom), and its L2 / R2 press for one frame
  in a vehicle is look left / right - a frame aside, then back. Now a wheel bound to L2 / R2 is that on foot only; in a
  vehicle and in a zooming scope (the last frame's camera mode) it does what the unbound wheel does.
- **The radio.** The vehicle's station: **+0x2A0**, u8, 0..9 the stations, 10 off (11 positions; VCS +0x2BA with 10):
  found by L1 presses in a spawned taxi, 4, 5 ... 10, 0, 1. `input.vehicleRadio`, `radioPositions` - VCS's code: a
  notch down is L1 (next), a notch up puts the station two back and presses L1. Checked: 3 down 1 -> 4, 1 up -> 3.
- **The side views.** L2 / R2 held in a vehicle look left / right (both: behind), and the drive-by fires from them,
  as in GTA III / Vice City - checked with the mouse camera off. With it on, the mouse's car camera rewrote the heading
  and the camera's result every frame, so the side view never showed. `GameLayout::lookAsideButtons` (LCS: L2 | R2):
  held from a key or the gamepad (not a mouse button), the mouse camera leaves the car camera to the game, and takes it
  from the game again when they are let go. Checked with the user's keys: Q / E held gave the side views, shots fired
  (ammo 50 -> 44), the view went back behind the car after.
- (A trap met on the way: tests take the settings from a copy of the user's lcs.ini; an older copy still had Z / X as
  L2 / R2, which made L1 / R1 look like the side buttons for a while.)

**The detonator (2026-11-16).** Enhancements > Combat: **Switch weapons with the detonator**
(`enhance.detonator_switch`, off; `LCS_DETONATOR_SWITCH`), in `src/game/lcs_weapons.cpp`.

- **The game's rule.** The original refuses to cycle while the detonator (type 0x22) is in hand.
- **How the pad is read.** CPad's cycle buttons are L2 (+0x0C, previous, 0x171E40) and R2 (+0x10, next, 0x171EB0),
  "just down" against the last frame's state 0x30 further on. They need the controls enabled (+0x82 zero) and a
  control mode +0x7E of 0..4.
- **The hook.** On ProcessWeaponSwitch 0x34BE08 (ped, pad). With the setting on, the detonator in hand and a cycle
  button just down, it replaces that call by **CPed::SetCurrentWeapon(ped, slot) 0x1E13A0**, a tail call, for the
  next / previous slot that holds a weapon: fists, melee, or ammunition.
- **Afterwards.** The detonator stays in slot 9, so the game's own cycling reaches it again, and firing it sets the
  grenades off.

Checked:
- **On.** Thrown, then next went to fists, katana, the grenades; previous to the katana. Cycling back reached the
  detonator, and firing set them off and gave the remote grenades back.
- **Off.** Blocked, as the original.

## Trainer (2026-11-16)

The trainer key (F5, Back + RB) opens VCS's trainer menu (`src/ui/trainer_menu.cpp`, titled LCS TRAINER, `kLcs`).
`src/game/lcs_trainer.cpp` implements `game/vcs_trainer.h`'s interface for it; `vcs_trainer.cpp` is left out of the
build (CMakeLists.txt), since its script VM addresses and command numbers are VCS's. Pages:

- **Player**: god mode, heal, never wanted, set wanted level, add money, infinite sprint, police / everyone ignore you,
  Toni's outfit, save game.
- **Weapons**: any weapon (put in his hand on foot), the cheats' three sets, unlimited ammo, no reload, fast reload,
  remove all.
- **Vehicles**: spawn any car, bike or boat (75; in it with Get in spawned vehicles), vehicle invincible, repair, flip
  upright, boost, random paint.
- **Teleport**: the 24 districts, save / return to a position. **Camera**: Hide HUD only. **World**: time of day,
  freeze time, weather, game speed.
- Not on LCS: missions, the free camera (VCS's modules).

Two ways in, both from the frame boundary and only while the game's clock runs: the weapons (and the repair's engine
and tyres) are the cheats' own guest calls, chained (below); everything else is a short script on the game's script VM
("The script VM" below), as VCS's trainer does. Control channel (tests): `trainer state | toggle <god|wanted|ammo|
reload|sprint|fastreload|police|ignore|vehicle|warp|freeze|hidehud> 0|1 | list vehicles|weapons|landmarks|weathers |
notices | heal | money N | setwanted N | weapon T | loadout N | noweapons | spawn MODEL | repair | flip | boost | paint
| teleport N | savepos | returnpos | time H | weather W | speed PERCENT | scm <hex>` (`ammo` / `noreload 0|1` still
work).

**How the game gives weapons.** This was found with a write watch (`watch` on the player's weapon slots, ped+0x594,
with `VCS_WATCH_STACK=1`) while entering the weapons cheat. The writers were CWeapon::Init 0x2A2650, called from
0x1E1314 inside **CPed::GiveWeapon 0x1E1180** (ped, type, ammo, 1), called from the cheat **FUN_0016C838**. The
other two sets are FUN_0016CA70 and FUN_0016CC80. Each cheat does the following:

1. Shows its text (0x23EF60).
2. Calls **CStreaming::RequestModel 0x18B400** (model, 1) for every weapon model.
3. Calls **LoadAllRequestedModels 0x18F648** (0).
4. Calls FindPlayerPed 0x107368, then GiveWeapon for each weapon.
5. Calls **SetModelIsDeletable 0x18FC38** for each model.
6. Adds 1000 to 0x3D9CE0 and sets gp-0x6600 to 1. These look like the cheat counters. The trainer leaves both
   alone.

Related functions:

- **CPed::SetCurrentWeapon(ped, slot) 0x1E13A0**: removes the old weapon model (0x1E0F50) and sets +0x6B8. For the
  player it also sets the player info's +0xB64. Then it adds the new model (0x1E0E10).
- **SetCurrentWeapon(ped, type) 0x1E1470** goes through the slot lookup 0x1E1380 (the weapon info's +0x68).
- **CPed::ClearWeapons 0x1E16C8** shuts down the 10 slots (CWeapon::Shutdown 0x2A2728), then selects fists.

**Weapon table.** The table is at `*(*(0x3D9B48)+4) + type*0x70` and has 37 entries (0..36). Its fields:

| Offset | Field |
|---|---|
| +0 | fire type: 0 melee, 1 instant hit, 2 projectile, 3 area, 4 camera |
| +4 | range |
| +0x10 | clip size |
| +0x14 | damage |
| +0x60, +0x64 | models (-1 for none) |
| +0x68 | slot |

Two weapons have a second model: the remote grenades (270, plus the detonator 291) and the minigun (290 and 294).

Weapon types:

| Type | Weapon |
|---|---|
| 1-11 | knuckles, screwdriver, golf club, nightstick, knife, bat, hammer, cleaver, machete, katana, chainsaw |
| 12-15 | grenades, remote grenades, tear gas, molotovs |
| 16 | the rocket (the projectile) |
| 17-18 | pistol, .357 |
| 19-21 | shotgun, combat shotgun, stubby shotgun |
| 22-25 | Tec-9, micro SMG, MAC-10, SMG |
| 26-27 | M4, AK-47 |
| 28-29 | sniper, laser sniper |
| 30-33 | rocket launcher, flamethrower, M60, minigun |
| 34 | detonator |
| 35 | the helicopter's gun |
| 36 | camera |

The names were checked against the HUD icon each weapon shows.

**Weapon slot.** Each slot is 0x1C bytes at ped+0x594: type, state, +8 ammo in the clip, +0xC ammo in total.

**Calls from the frame boundary.** The trainer queues the cheat's own sequence. Each call is chained from the
limiter hook (`frameBoundary`, `lcs_overrides.cpp`) with its `$ra` set to the limiter's entry 0x2B5400. When it
returns, the hook runs again and recognises the return by `$ra` == 0x2B5400. It then puts the caller's `$ra` / a0
back and chains the next call or runs the limiter. A whole set is therefore given in one frame, as the cheat does.

The first version skipped the limiter for the frame instead, as the mouse aim had done. Six skipped limiters in a row
killed the game thread: `[guest-branch:missing-target] JALR source=0x2c8f6c target=0x0`. That is FUN_002C8E40
calling a virtual function on each entry of the list at 0x60E408, and one entry had a null vtable entry. The mouse aim
now returns into the limiter the same way. The trainer only acts while the game clock (0x3D9B70) runs. In the pause
menu it answers "Only while you play".

**Checked** (scratch tests: the trainer command, then the slots read back, screenshots at 1920x1080):

- **Each weapon on its own.** All 33 weapons were given one by one. Each lands in its slot with its ammunition and
  goes into his hand, with the right icon on the HUD.
- **Sets and removal.** The three sets match the cheats' slot for slot. Remove all weapons leaves every slot empty.
- **Ammo toggles.** Unlimited ammo keeps the total at 9999. No reload keeps the pistol's clip at 17 through 3 s of
  firing.
- **The menu.** F5 → Weapons → Give weapon gives the selected weapon.
- **Pause and car.** Nothing is given in the pause menu. In a car the weapon is given but not put in his hand.
- **The mouse aim afterwards.** It still enters, fires through the circle and releases.

### The script VM (2026-11-16)

Found from the script Init 0x109A88 (`tools/xmatch.py` from VCS's 0x2551D0: the only VM function that matched), its
callers, and the handler blocks decompiled (`tools/eedecomp.py`). The VM is GTA3's, not VCS's:

| What | Where |
|---|---|
| ScriptSpace (MAIN.SCM); an IP is an offset from it | `*(0x3CF0F4)` (gp - 0x7DFC) |
| Active / idle `CRunningScript` lists (+0 next, +4 prev, insert at the head) | 0x3D9C00 / 0x3D9C04 (remove 0x10A1B8, add 0x10A1F0: VCS's code) |
| Script id counter | 0x3CF100 |
| Pool | 0x64B110..0x65BF10, 0x21C bytes each |
| StartNewScript(ip) | 0x10A210: idle -> id, Init, IP, active list, +0x20C = 1 |
| CTheScripts::Process / one script / one command | 0x10A288 / 0x10A678 / 0x10A7A8 |
| CollectParameters(script, &ip, n, out 0x3DF320) | 0x1094C8 |
| Variable address | 0x1098D8 |
| A mission is running (u8) | 0x3D9C29 (cleared by TERMINATE_THIS_SCRIPT on the mission's script) |

`CRunningScript` (from Init): +0 next, +4 prev, +8 id, +0x10 name (8 chars, `"id%02i"`), +0x18 IP, +0x1C 16-word gosub
stack, +0x5C (u16) its depth, +0x60 0x6A-word locals, +0x200 / +0x204 the timers (variables 0x0A / 0x0B), +0x208 the
local frame base, +0x20C active, +0x20D the condition result, +0x20E launched as a mission, +0x210 wake time, +0x214
(u16) the IF's count, +0x216 NOT, +0x217 death / arrest check (Init sets 1; SET_DEATHARREST_STATE 0x116), +0x219 the
mission script.

**Bytecode.** Opcode u16, bit 15 the NOT. Arguments: a type byte - 0 end, 1 / 2 zero, 3 / 4 / 5 a float of one / two
/ three high bytes, 6 int32, 7 int8, 8 int16, 9 float32 - or a variable: 0x0C + n the local n (0x0C..0x6B), 0x6C..0xCB
a local array, 0xCC..0xE5 a global ((b - 0xCC) * 256 + the next byte), 0xE6.. a global array. VCS's assembler works as
it is.

**Commands.** ProcessOneCommand dispatches by hundreds to 17 functions (0..99 a jump table at 0x3A6320; 100..199
0x10DA48; 200..304 0x10FF30; ... 1600..1699 0x273080). The numbers are GTA3's up to ~0xC6 (0x4E TERMINATE, 0xA5
CREATE_CAR, 0xC0 SET_TIME_OF_DAY), then shifted by +5 (IF is 0xDB, ADD_SCORE 0x10E) and by +4 later on. Each one the
trainer uses was read in its handler:

| Opcode | Command | The handler |
|---|---|---|
| 0x004E | TERMINATE_THIS_SCRIPT | active -> idle, +0x20C = 0 |
| 0x00A1 | SET_CHAR_COORDINATES (char, x, y, z) | z <= -100: the ground; the vehicle if he drives |
| 0x00A5 | CREATE_CAR (model, x, y, z, out) | CAutomobile 0x780 (0x1221D0), CBike 0x650 (0x154A88), CBoat 0x590 (0x17CED0) |
| 0x00AB | SET_CAR_COORDINATES | |
| 0x00C0 | SET_TIME_OF_DAY (h, m) | 0x1F87E0 |
| 0x010E | ADD_SCORE (player, n) | Players[i] +0xBC |
| 0x0112 / 0x0115 | ALTER_WANTED_LEVEL (player, n) / CLEAR_WANTED_LEVEL | 0x34D770 -> CWanted::SetWantedLevel 0x2F4C48 |
| 0x0162 | SET_TIME_SCALE | 0x3D9CE4 |
| 0x017A | SET_CAR_HEADING (car, degrees) | 0x2EB388: SetRotateZ 0x26BBC8 (the whole matrix, up = z), position kept |
| 0x01BB / 0x01BC | FORCE_WEATHER_NOW / RELEASE_WEATHER | 0x325728 / 0x325748 |
| 0x01C8 | MARK_CAR_AS_NO_LONGER_NEEDED | |
| 0x01FC / 0x03C4 | SET_POLICE_IGNORE_PLAYER / SET_EVERYONE_IGNORE_PLAYER | ped +0x808 bits 48 / 49 |
| 0x0229 | SET_CAR_HEALTH | +0x268 |
| 0x022E | CHANGE_CAR_COLOUR | +0x1F0 / +0x1F1 |
| 0x024C / 0x024E | REQUEST_MODEL / MARK_MODEL_AS_NO_LONGER_NEEDED | |
| 0x02B0 / 0x02B1 | SET_CHAR_PROOFS / SET_CAR_PROOFS (5 flags) | +0x40 bits 58, 59, 50, 60, 61 |
| 0x02F0 | RESTORE_CAMERA_JUMPCUT | 0x292CD8 (TheCamera, 0) |
| 0x0335 / 0x0336 | SET_PLAYER_NEVER_GETS_TIRED / SET_PLAYER_FAST_RELOAD | Players[i] +0x16C / +0x170 |
| 0x0367 | WARP_CHAR_FROM_CAR_TO_COORD | |
| 0x036F | WARP_CHAR_INTO_CAR (char, car) | 0x1F0078 |
| 0x03D0 | LOAD_SCENE (x, y, z) | |
| 0x03F2 | SET_UPSIDEDOWN_CAR_NOT_DAMAGED | +0x678 bit 48 |
| 0x04BF | SET_CAR_FORWARD_SPEED | move speed +0x70 (n / 60) |
| 0x041C | LOAD_AND_LAUNCH_MISSION_INTERNAL (n) | in the 0x3EE block (0x267490, its jump table at 0x3BB300): reads mission n from MAIN.SCM at `table[n] + 8` to `table[n+1]` (the table at 0x65E170), StartNewScript, +0x20E / +0x219 = 1, 0x3D9C29 = 1 (2026-12-05) |
| 0x03DD | ACTIVATE_SAVE_MENU (no arguments) | a save point's menu, wherever the player is (GTA3's 0x03D8 + 5); tried from the trainer's script 2026-12-12: screens 42 / 44 / 45 / 48 and a working save |
| 0x0435 | WARP_CHAR_INTO_CAR_AS_PASSENGER (char, car, seat; -1 any) | 0x1F0420 (ped, car, seat) |

**Missions** (2026-12-05, for GitHub issue 6): the table at 0x65E170 holds each mission's offset in DATA/MAIN.SCM
(the disc's; read at `offset + 8` up to the next one). Read from a running game and named by the first text keys in
each mission's code (`build/analysis/lcs_scm`, scratchpad `missions.py`): 0-8 the init scripts (INITOB ... INITSAV), 9 VIC1,
10-47 the side jobs (taxi 10, ambulance 11, cop car 12, crash 13, fire truck 14, trash 15, RC 16-19, PCJ 20,
noodle / pizza 21-22, TT1-TT10 24-33, car / bike sales 34-35, races 36-41, ...), 48-53 VIC2-VIC7, **54-61 SAL1-SAL8**,
62-70 JDREF / JDT1-JDT8, 71-75 MAC1-MAC5, 76-80 MAR1-MAR5, 81-86 SALS1-6, 87-91 RAYS1-5, 92-98 DONS1-7, 99-102
NEDS1-4, 103-107 SALH1-5, more after. **SAL8 (61) is "Driving Mr. Leone"** (its opening: Salvatore paranoid about the
mayor). Launched with `trainer scm 1c04073d4e00` from the save's spot, it plays its cutscene and spawns Salvatore at
his mansion (1455, -188, 55). Its script's coordinates, in order: (922, -340), the Callahan Bridge's Portland side
(900, -919), the raised span (723, -919), cameras at (680, -933, 55), then LOAD_SCENE at the Staunton end
(437.4, -920.1, 39) and (300.9, -920.1, 46). The bridge runs along y = -920 from x 1037 (Portland) to 300 (Staunton).
LOAD_SCENE at the Staunton end, run alone during the mission, returned normally (the frame counter went on).

**Driving Mr. Leone froze at the bridge jump** (GitHub issue 6, 2026-12-05; reproduced by the user through the
trainer's Missions page). The stall report (`<data>/logs/stall-*.txt`): no game frame for 6 s, the EE "running" with
its cycles going on, but the PC at 0x17FFF0 (ra 0x17FCEC) in all four snapshots - a guest block run for ever. 0x17FFF0
is the last block of `fn_0017f330` (vehicle physics), which ended at 0x180008: `tools/find_missing_functions.py` had
taken 0x180008 - a constant or data word that happens to hold that value - for a function pointer, so the function
was cut right after its last instruction, `bc1f` at 0x180004, and its delay slot became a function of its own. The
recompiler gave the cut function no way on when the branch was not taken: it returned with the PC still at the
block's start (0x17FFF0), and the scheduler ran that block again, for ever. The path is taken for one sign of a float
at +0x28 of the vehicle - in the air, on the jump. Of the map's 5,916 functions only this one ended on a branch. The
tool now refuses a branch's delay slot as a function start; `fn_0017f330` runs to 0x18000C with its delay slot, the
not-taken path going on at 0x18000C. Needs a recompile (the committed function map changed).

**The trainer's Missions page** (F5 > Missions; `trainer mission N` / `trainer list missions` on the control channel):
the 70 story missions in each giver's order (`kStoryMissions` in lcs_trainer.cpp: the table index and the text key),
titled from the game's own text by those keys - all 70 resolve (Home Sweet Home ... Cash in Kazuki's Chips). Launching
queues LOAD_AND_LAUNCH_MISSION_INTERNAL, refused while a mission runs (0x3D9C29), the free camera turned off first.
Checked: Driving Mr. Leone launched from the list plays its opening. The side jobs need their vehicles and are not
offered yet.

Started at its giver's marker, back where the player was (the user, 2026-12-05: launched from the safehouse he had to
drive to Salvatore's first). MAIN.SCM's dispatch block 0x268B5..0x28CDF checks the player at each giver's marker
before launching that giver's missions; the coordinates before each launch are in `kStoryMissions` (Vincenzo
(1142, -1103), Salvatore (1379, -301), JD (908, -414), Ma (1199, -344), Maria (1129, -476), Salvatore's Staunton
calls each their own, Ray (-111, -330), Donald Love (200, -1517), Ned (34, -1140), Shoreside (-1242, -55) /
(-972, -187), Toshiko (310, -1373); Home Sweet Home at the start (1031, -650)). The launch script moves the player
(and his vehicle) there first. Where he was is kept; when the mission-running byte drops (passed, failed, wasted,
busted) the trainer waits 4 s and until he has been alive for 2 s (after Wasted the game puts him at a hospital
first), then moves him back - "Back where you started the mission". Another mission started meanwhile cancels it.
Checked: Driving Mr. Leone from the safehouse started at (1379, -301); Toni killed, respawned at the hospital
(1144, -589), then back at the safehouse. `LCS_MISSION_RETURN_LOG=1` logs the states.

**Marker, not retry point (2026-12-13).** The user: in Driving Mr. Leone Toni appeared away from the point and had to
chase Leone's car to start it. Those coordinates are not the markers: each launch block runs 0x0593
SET_MISSION_RESTART(x, y, z, heading) first (writes 0x42B160 and the flag 0x3D9E00), the point a failed mission
restarts from. The giver's script (SALGOV, VICGOV...) waits at the marker - the locate before its launch - and puts
Toni there itself: Salvatore's 0x83D1 shows him at (1482.65, -170.91) for its camera, then at the marker (1455.7,
-187.3, 55.3) heading 90, then launches. `kGiverMarkers` holds them per mission range: Vincenzo (1127.2, -1108.3),
Salvatore (1455.7, -187.3, 55.3; also his two Staunton missions 103 and 107, given in Portland), JD (895.1, -425.6,
13.9), Ma (1219.8, -319.7, 27.4), Maria (1116.4, -481.2), Ray (-174.9, -314.9), Ned (18.1, -1125.3, 26.45), Toshiko
(323.1, -1360.8, 27.43); z -100 finds the ground. The others keep `kStoryMissions`' point. The launch script moves him
to the marker, then runs 0x0593 with the table's retry point as the game would, then LOAD_AND_LAUNCH. Checked: SAL8
starts at (1455.7, -187.7) next to Salvatore, the yellow car blip waiting; before, at (1379, -301) the car sat in the
street or drove off (when another mission's 0x0593 was still set).

**The way back behind a fade (2026-12-13).** The user: the jump back was abrupt. The trainer now fades to black first
(SET_FADING_COLOUR 0x016E 0,0,0; DO_FADE 0x016F 700 ms out), waits 0.5 s in black, moves him and fades in (800 ms).
It starts only once the game's own camera follows him again - TheCamera 0x43BBF0, the active cam byte +0x10C, the
mode at +0x220 + cam * 0x2B0 + 0x40 is 4 (on foot) or 18 (in a vehicle) for 1.5 s - because the first death plays a
hospital tutorial (~38 s of fixed shots, mode 15) that kept its camera at the hospital when he was moved under it; 60 s
after the end it goes anyway. Toni's flat: taken back inside from the street he lands in the empty shell below its
floor (the inside only exists after its door's script, MAIN.SCM 0xD860, swapped the buildings, 0x03BB, and set area
1); running the door script's steps ourselves put him on the floor in area 1 but the rooms stayed dark and bare. So a
mission started in the flat (area 1, within 15 m of it) brings him back outside its door, in the alley at (1151.2,
-247.0, 17.3). Not 2 m west: the row of outfit pickups MAIN.SCM places at x 1148.87, y -247..-237 - landed on the first
he took it (a new player ped, a 6 s stall, back inside). Checked: SAL8 from the flat and from the street, Toni killed,
hospital, tutorial, black, then the alley facing the red door / the street spot, the radar there.

**Handles.** The player commands take the player's index (0); the char and car commands a pool handle, index << 8 |
the pool's flags byte (CPool::GetAt 0x112068 / 0x111FF8). The trainer computes them on the host: peds `*(0x3D5AE8)`
{entries, flags} 0xCD0 each (the player is index 0, handle 1), vehicles `*(0x3D5AEC)` 0x780 each.

**The trainer's scripts** are VCS's method (docs/vcs-reference/game-internals.md 11d): an idle script, Init as the
game's (zeroed; the death / arrest check off), the code in its own locals 16.. (+0xA0, 360 bytes; locals 0..15 free
for outputs), the IP pointing there (an offset below ScriptSpace: 32-bit wrap-around), at the head of the active list.
The game runs it in its next frame; it ends with TERMINATE_THIS_SCRIPT. One at a time, so an action sees what the one
before did. A script still waiting when the clock stops (a pause) is taken back out; a model is requested and polled
(the streaming info `*(0x3D0CC8)`, 0x14 each, +0xC 1 = loaded) before the script that uses it.

### Outfits and saving anywhere (2026-12-13)

The user's list: Toni's clothes changed at any time, and saving anywhere. Both are on F5 > Player: **Outfit** (a page
of 16) and **Save game**. On the control channel they are `trainer outfit N` and `trainer savegame`.

**How the wardrobe dresses him.** Read from MAIN.SCM's safehouse wardrobe (CLOTHA / NOCHANG texts near 0x12CDB; its
dressing block 0x12295..0x12478):
- **0x0357 UNDRESS_CHAR** (char, model name: 8 bytes, no type byte), then **0x0390 LOAD_ALL_MODELS_NOW**, then
  **0x0358 DRESS_CHAR** (char). These are GTA3's 0x0352 / 0x038B / 0x0353 + 5.
- The char is the global **0x21C** (the player's char as the main script keeps it; 0x218 is the player).
- The wardrobe keeps the outfit index in the global **0x215**. The start-up block at MAIN.SCM 0x7200 maps models back to
  that index.
- Index to model: 0 PLR3, 1 PLR, 2 PLR5, 3 PLR7, 4 PLR4, 5 PLR2, 6 PLR6, 7 PLR8, 8 PLR9, 9 PLR10, 10 PLR11, 11 PLR12,
  12 PLR13, 13 PLR14, 14 PLR16, 15 PLR15. The names are the game's OUTF_00..OUTF_15 texts (casual, Leone suit, overalls,
  Avenging Angel, chauffeur, lawyer, tuxedo, the King, Cox mascot, underwear, superhero, dragon, Antonio, tracksuit,
  goodfella, wiseguy).

**Found on the way:**
- **The trainer's pool handle for the player (1)** made DRESS_CHAR end in a null call: the game thread died
  (`[guest-branch:missing-target]` at 0x1F11D4, a0 0). Passing the global 0x21C, as the wardrobe does, works.
- **Without LOAD_ALL_MODELS_NOW** the game thread died the same way.
- **With the model alone**, a save made after the change loaded back in the Leone suit. With 0x215 set too, the outfit
  stays on after loading (checked with the Cox mascot and the tuxedo).
- **In a vehicle** the trainer refuses ("Get out of the vehicle first"): the wardrobe is walked into, and a change
  there was not tried.

**Save game** runs **0x03DD ACTIVATE_SAVE_MENU**: the save point's own menu, screens 42 / 44 / 45 / 48.
- **Not during a mission:** a save holds no mission in progress, and the game's save points are shut then.
- **Not in a vehicle:** the game does not open the menu there (tried: nothing opened, and the keys drove the car).
- **Where a loaded game starts** (the user's report, 2026-12-13: "you don't appear where you should"). At first a game
  saved in the street loaded at the Saint Mark's restart point (1138.8, -242.4) but at z 17.2, in a dark, untextured
  shell. A save made inside the flat loaded at z 23.06, inside.
  - **How the game does it:** the save point's script (MAIN.SCM 0x177A3, reached from each safehouse's block at
    0x2C8E1 / 0x2CB26 / 0x2CDCE, which set the restart point in globals 0x219..0x21B and the safehouse number 1..3 in
    global 0xD3) sets **global 6 = 1** and copies 0x219..0x21B to **globals 7..9**, then opens the menu. After a load
    the main script (0x7155) copies 7..9 back to 0x219.. and the resumed save script puts the player there
    (SET_PLAYER_COORDINATES at 0x179F2).
  - **Why the shell:** the flat's inside is not an area of its own. Its door's script (0xD860) swaps two buildings
    (0x03BB at (1165.8, -248.8, 19.9) and (1148.0, -241.0, 23.5), models -33 -> -34 and -35 -> -36) and sets the area
    (**0x04C0 SET_AREA_VISIBLE**; CGame::currArea is **0x3D8430**, saved at +0xC of the simple variables, read back by
    0x2F6358). Seen from the street, neither the area (tried: set while the menu was up, so the save held area 1) nor
    LOAD_SCENE brings the inside back.
  - **The fix:** the trainer's save sets global 6 = 1 and globals 7..9 to where the player stands, then opens the
    menu. A loaded game starts where it was saved, in the area it was saved in.
  - **Checked** (hidden, the rig card): saved in the Red Light District (1063.4, -306.3), it loaded there in area 0,
    with the street around him. Saved inside the flat, it loaded inside (z 23.06, area 1).
  - **Saves made before the fix** still start in the shell. The trainer's teleport gets him out.
- **The radar after loading** (the user's report, 2026-12-13): a game saved in the street loaded without the radar.
  - **Why:** after a load the script (0x48630, gated by global 6 == 1) calls the safehouse routine (0x2C257) with
    global 0xD3, the safehouse he is in (-1 outside one). The routine calls 0x2C252, **DISPLAY_RADAR 0**
    (**0x0586**, handler in FUN_0024DD28: 0 sets 0x3D9E08 = 1). Only the parts for safehouses 1..3 show it again.
    Then the script sets global **0x45C** ("in a safehouse") to 1.
  - **How it was found:** memory with and without the radar at the same spot, the differing 0/1 bytes poked one at
    a time (0x3D9E08), then a write watch during the load.
  - **The fix:** outside a mission, with 0xD3 -1, 0x45C 1 and the radar hidden for 30 running frames (only a
    trainer save loaded outside a safehouse leaves that), the trainer runs DISPLAY_RADAR 1 and sets 0x45C to 0, as
    leaving a safehouse does.
  - **Checked:** the street save loads with the radar. A save made inside the flat loads with 0xD3 = 1 and the radar
    hidden, as the game has it indoors, and the trainer leaves it alone.
  - **It broke the flat** (the user's report, 2026-12-13, v0.1.6: with any game, out of the flat and back in, its
    icons were gone - no door out, no wardrobe, no save; and walking on into the empty building below, a game saved
    there loaded in that "underworld"). Walking in passes through the same state: the flat's script (`interio`, its
    loop at 0x2C6BC; the way in at 0x2C814: 0x45C 0, global 0x8FB 0, the player within 1.5 m of the door, globals
    0x9E1..0x9E3 = (1147.6, -262.9, 16.2)) sets 0x45C to 1 and hides the radar while 0xD3 stays -1, and the trainer
    cleared 0x45C 30 frames later. The flat's script then took him for gone: its way out (the locate at (1146.47,
    -246.03, 22.45)) needs 0x45C 1. Now the check only runs in the 10 s (game time) after a load, seen as the player
    made again (no player ped, then one: MAIN.SCM 0x48600 creates him at 0x219..0x21B, then runs the post-load part
    at 0x48627). A first try took a jump of more than 3 s of the game clock (CTimer::m_snTimeInMilliseconds 0x3D9B70,
    saved with the game) for a load: on the user's machine walking into the flat (its scene loading) jumped it too,
    and the flat broke the same way. That still broke it in the user's own runs (the exe started directly; not
    under `run.py --control`, where a recorded session of the same steps worked): read from the running process
    (ReadProcessMemory on its 32 MB RDRAM block, found as the committed block whose 0x3CF0F4 points into it), inside
    the flat 0x45C was 0 with the radar shown, and `interio`'s stack slots held the way in, not its zone check's
    way out (the loop at 0x2C6C4: 0x46B 1 and the player not in zone LITTLEI -> 0x45C 0) - the trainer's check had
    fired. Inside the flat after walking in, the globals read that state for good, so the window after a load was
    the only guard. Now the check also needs the outdoors (CGame::currArea 0) and the flat's inside not swapped in
    (global 0x46B 0), held for 2 s of game time (30 frames were 0.25 s at 120 fps). How it was found: a write watch on 0x45C (`VCS_WATCH=17EBB70,17EBB74`; the watch now also prints
    the running script's name and IP when a0 / s0 / s1 is one) showed the game's 1, then the trainer's 0. `trainer
    scripts [NAME]` on the control channel lists the active scripts (IP, the stack words; all of NAME's words); the
    stack pointer is not among the first ones, so stale return addresses stay in the stack slots and show the path
    taken. Checked: a normal card, out (teleported onto the way out) and in (walked in through the door with the
    `gamepad` command; and teleported onto the door) twice: 0x45C 1 inside, the radar hidden there,
    the way out working each time; the street save still loads with the radar; the user's game saved in the empty
    building, moved to the door, went in and out again.
- **The clock:** saving moves it 6 hours on (21:54 -> 03:58), as at any save point.
- **Checked** (hidden, a copy of the rig card): F5 > Player > Outfit > Avenging Angel put it on; in a car the list is
  greyed out with the reason; the tuxedo, then Save game, slot 2, Yes, OK; the next run loaded it in the tuxedo.

### What else the trainer needed (2026-11-16)

- **The cheats** (FUN_0016C838.., decompiled as a block): health (0x16D0D8: health = the player's most, Players[i]
  +0x178 byte; a car's health 1000, then its damage manager +0x350: engine 0x32FCB8 (dm, 0), wheels 0x32FC50 (dm, i,
  0)), armour (0x16DBF0: +0x4BC = the +0x179 byte), $250,000 (0x16DB40: Players[i] +0xBC), wanted up / down (0x16DC90 /
  0x16DD40: CWanted at ped +0x7F0, its level at +0x810), the weathers (0x16DDD0..: 0x325728 with 0, 4, 1, 2, 3), game
  speed up / down (0x16D9D8 / 0x16DA88: the time scale 0x3D9CE4, 0.25..4), a vehicle by model (0x16D228(model), at the
  nearest car path node: the Rhino 0xA2 0x16D4E8, the Trashmaster 0x8B 0x16D508). Each cheat also shows its text, adds
  1000 to 0x3D9CE0 and sets gp - 0x6600 (counters, presumably): the trainer does not call them.
- **The clock**: hours 0x3D9B74, minutes 0x3D9B80 (GET_TIME_OF_DAY's).
- **Vehicle models** (CModelInfo::ms_modelInfoPtrs `*(0x3D8720)`, count 0x3D9BA0): +0x10 type (6 = vehicle), +0x2E the
  game name (a text key: SPIDER, LANDSTK), +0x38 the class (0 car, 1 boat, 2 train, 3 helicopter, 4 plane, 5 bike, 6
  the ferry; the checks 0x31F948 / 0x31FA68). Vehicles are 130..216; 211..216 (RC planes, helicopters) have no text and
  are left out: 75 to spawn.
- **The text** (`CText` at `*(0x3D89B8)`: +0 entries {u32 text, char key[8]} sorted, +4 u16 count; CText::Get 0x332E68
  -> 0x332058, binary search 0x332100) is in the language the player chose (the user's: Spanish), and so are the names.
  Accented letters are Latin-1 less 0x40 (0xB3 o acute, 0xBA u acute, 0xB1 n tilde, 0x81 A acute); 0xC0..0xFF are the
  font's own symbols.
- **The zones** (CTheZones `*(0x3D7750)`: +8 the districts (u16 count +0x14), +0xC the info zones (+0x16), +0x1C the map
  zones (+0x68); 0x38 bytes each: the text key, then the box min / max). Find by label 0x2D37A0.
- **The path nodes** (`*(*(0x3D0314))`, 0x14 each: x / y / z int16 * 1/8 at +4; ThePaths +0x14 the count 5519, +0x18 the
  car nodes 2196, first). The teleports are each district's car node nearest its centre, inside it and out of tunnels,
  at the node's height + 1 m: the box centres had put him on a Torrington roof, in the sea at Portland Beach and Rockford
  and in mid-air at Saint Mark's.
- **The wanted level's cap**: SetWantedLevel caps at CWanted::MaximumWantedLevel 0x3D829C (the chaos at 0x3D82A0). In
  the first mission (Home Sweet Home) even the level written straight into CWanted reads 0 a frame later: something
  clears it every frame. The trainer says so ("This mission keeps the wanted level down") instead of a level that is not
  there.

**Checked** (scratch tests from a new game, each action read back in memory; screenshots at 1280x720):

- **Player.** Money +10,000. Heal from 30 to 100 / 100. God mode: the five proof bits set, health written to 10 back at
  100, off clears them. Never wanted refuses a level. Sprint, fast reload, police / everyone ignore: their fields set and
  cleared.
- **World.** 22:00 set; frozen for 5 s at 22:00; rain (screenshot); game speed 50 % and back.
- **Vehicles.** The Banshee spawned with him in it; repair from 300 to 1000; paint (new colours); boost (moving); flip
  after a real roll-over (up 0.93 -> 1.0); vehicle invincible (proofs, health held); from the car onto a PCJ-600, from
  the bike onto a Faggio, then a Kuruma, each with him in it; a Predator on foot.
- **The first car-to-bike change failed**: the old car, still at boost speed and driverless, ran into the new bike and
  knocked him off. The old vehicle is stopped now before the change.
- **Teleports**: all 24 on a street (contact sheet), save / return.
- **The menu**: its pages, the vehicle list with the game's names (accents right), Hide HUD.
- **Weapons as before**: set 2 slot for slot, the M4 in hand, no reload holding the clip at 30.

### The user's first trainer report (2026-11-16)

- **Repair did nothing visible.** It set the health (and the health cheat's engine / tyres), so the dents, the loose
  panels and the smoke stayed. It now repairs as the Pay 'n' Spray (FUN_00195238, found from the stores of 1000.0 into
  a vehicle's +0x268): health 1000, the fire timer cleared (+0x6E0 a car, +0x5D8 a bike), then **CAutomobile::Fix
  0x138648** / **CBike::Fix 0x1619F0** (the damage manager reset 0x32FB68, every component frame put back, the wheels).
  Checked: a car wrecked with 0x5F7 (doors, panels, engine broken: its damage manager 00fa0200 0000 0303030303..)
  came back to a new car's bytes and 1000. A door left swinging stays open until the car moves, as after the Pay 'n'
  Spray. (0x5F7 is the opposite of a repair: health 0, doors and panels damaged.)
- **Freeze time changed the weather one after another.** It set the time of day again every 10 frames; the minutes went
  back each time, and CWeather::Update (0x324C50) takes the hour's fraction going back for a new hour: the next
  weather of its list each time. CClock::Update (0x1F88C0) adds a minute when the game clock is a game minute past its
  last tick (**0x3D9DD4**; SetGameClock 0x1F87E0 sets it to now): the trainer now keeps that tick at the game clock every
  frame. Checked: 20 s frozen at 12:16, the weather unchanged; the clock ran on when unfrozen.
- **The camera behind a vehicle looked down with the trainer.** Two causes:
  - With a menu open (F2 / F5) the mouse camera turned itself off (`on = mouseCamera && !blocked`), so the game's own
    camera took over behind the vehicle for that while, and the mouse camera took its pitch back on closing. It now
    stays the camera, held still (the mouse motion dropped while blocked). Checked: the pitch the same before, during
    and after 3 s of the menu.
  - After the trainer's warp into a vehicle the view tipped over it to look straight down within ~1.5 s (also with no
    menu). The game eases its car camera's pitch toward a target of its own with a speed, **CCam +0xE4** (the
    heading's +0xF4); the mouse camera wrote the pitch every frame but not the speed, and where the game's target is
    not that pitch (after a warp: there is no getting in to settle its camera) the speed built up under it: +0xE4 0 ->
    -0.027, the pitch out 0.116 -> 1.1. With the mouse camera off the game's camera stayed level, and a normal entry
    never moved the speed. The speed is now zeroed with the pitch (`GameLayout::directAlphaSpeed`). Ruled out on the
    way: the camera's target (TheCamera +0x494 is the car either way), RESTORE_CAMERA_JUMPCUT (in the warp's script and
    a frame later), WARP_PLAYER_INTO_CAR (0x36E) instead of the char's, the car's AI mode (+0x198) and a ped flag.
    Checked: a warp on an open street (Chinatown) and the three spawn variants all level (front z -0.113..-0.116).

## Fire and crowds: rigid models and car reflections native (2026-12-02)

The user's play session (7 min, the player's settings: 1440p, MSAA 8x, textures x4, 240 cap; `PS2X_PERF_LOG` and a
sampler of position / camera every 0.5 s): 97 fps on average, but 45-60 for two minutes of chaos by a parked car in
Portland, and 85-90 driving through busy parts. In every dip the game thread stayed at 3-6 ms and the GPU under 1 ms;
the render worker grew with the draws still run on the VU1 (`gs_vu1` in the perf CSV): ~11 us each, 270-400 a frame
driving calmly (2-3 ms), 500-550 in busy parts (5-6 ms), 940-1,390 in the fire (11-16 ms). Reproduced at the same
spot (cars blown up by the trainer, the camera turning): `gs_vu1` 57 -> ~1,000, render 1.5 -> 10.6 ms, ~120 -> ~55 fps;
`VCS_PROFILE_THREAD=RenderWorker`: VIF1 unpacking and the compiled VU1 programs, the worker never idle.

`PS2X_HLE_STATS=1` named what ran on the VU1: three stage tables of program 0x0030 that `vcs_hle_world.cpp` reproduces
for VCS - 0x19 with lighting 0x4ff (rigid lit models: vehicles, props), 0x13 (the vehicles' environment-map pass) and
0x16 (skinned peds). Their code checks hash VCS's VU1 image, so LCS's never matched. LCS's microcode against VCS's
(both ELFs, `game/*/vu1_uploads.txt`): every upload is VCS's byte for byte except 0x153110 (0x2b50, 256 pairs) and
0x153910 (0x3350, 60 pairs). The 0x19 / 0x13 image (hash C50B229E888E4C11) only differs at 0x3350-0x3400, past what they
run; the 0x16 image has LCS's own skinning routine (0x2d28: no separate path for more than 6 vertices, at least 6
always processed) - not reproduced yet.

- **0x19 accepted** for LCS's image (`rigidCodeResident`; `PS2X_HLE_LCS_RIGID=0` = VU1): `PS2X_HLE_VERIFY=1` over the
  fire scene, 3.6M fast-path packets / 155M vertices exact, clipper 48,914 exact, 0 off. Screenshots against the VU1
  path at the same moment: the same picture; two trailer driving shots look right.
- **0x13 accepted too** (`envCodeResident` with LCS's image; `PS2X_HLE_LCS_ENV=0` = VU1). Its packets reproduce
  exactly in verify (310,745). A first screenshot with it native showed huge stretched translucent car-coloured
  polygons, so it was held back and checked again with native drawing on: `PS2X_HLE_ENV_CHECK=1` (new, debug) runs the
  env packets on the VU1 with the rest native and compares the reproduction's kicks with the VU's - 687,636 fast-path
  packets exact; clipped packets differ only in STQ.w, which the GS ignores (the clipper's empty kicks left out). A
  screenshot a second through the fire scene with the VU1 path showed the same slabs: a car blown into the camera,
  the camera inside it, under the player's motion blur. Not a native bug.
- **0x16 (skinned peds) left**: LCS's skinning routine (0x2d28) is its own; to be reproduced and verified like VCS's.
- Measured (fire scene, hidden, 2560x1440, 240 cap, `chaos_prof.py`; the fire's load differs run to run, so three runs
  each): VU1 for everything (the start) calm ~89-105, fire 65-70 fps; rigid native, env on the VU1: calm 104 / 109 /
  109, fire 92 / 72 / 81; **both native: calm 126 / 128 / 138, fire 77 / 93 / 99** (render worker 1.3-1.9 ms calm,
  2.4-4.6 in the fire; `gs_vu1` 41-108 a frame against 355-830).

## Dense views (2026-12-02)

The user: the frame rate drops by more than 20 fps just by looking towards some parts of the city, and it never holds
steady. `spin.py` (scratchpad: Toni still, the camera in 16 directions for 2 s each, the perf CSV cut by direction, the
`perf` command per direction for `worker_ms` / `gs_ms`) at Saint Mark's, 2560x1440:

- **MSAA 8x** (the player's setting) holds the GPU to ~80 fps in every direction: 8x 73-99, 4x 80-163, off 83-164.
  Recommended 4x.
- **Dense views**: towards the centre (68-180 degrees) 3,500-4,900 draws a frame against 1,300-1,800 towards the
  water; 80-90 fps against 155-165 without MSAA. Game thread 3-4 ms either way; the render worker 10-12 ms and the GS
  stage 9-17 ms in the dense views, 4-6 ms in the light ones. (`render_ms` in the CSV is only the worker's VU1 part;
  the `perf` command's `worker_ms` is all of it.)
- Profile of both threads (a `--quick` build: ThinLTO inlines into `processVIF1Data` and misattributes): texture
  uploads ~23% (`UploadImage` 13-15%, `hashBytes` ~5%, CLUT ~4%), VIF unpacking ~11%, VU1 programs still emulated
  ~12%, native drawing ~5%.
- `PS2X_HW_UPSTATS=1`: **~10,000 texture uploads a frame (~8 MB), none skipped** - LCS sends a texture and its CLUT
  before each draw, and the CLUT lands in one of the texture's pages, so the "same upload, pages untouched" skip never
  holds (a larger `m_uploads` cap changed nothing). The next thing to do: tell repeated uploads apart without page
  generations (VCS named textures by the game's raster with hooks).
- Upload timers (temporary, in `UploadImage`): ~16,000 uploads a frame in dense views; per 5 s queueing (`deferUpload`)
  0.9-1.6 s, hashing ~0.55 s, the rest ~0.3 s - ~45% of the GS stage. The lazy queue already wrote almost nothing (5.07M
  of 5.3M uploads made obsolete unwritten); the cost was the bookkeeping per upload. 6.9M of 8.1M texture binds were the
  texture just bound: most uploads re-send what is still queued.
- **Done: re-sends of a still-queued upload skipped** (`gs_hw.cpp`, PS2RECOMP_PATCHES): the same destination,
  rectangle, size and hash as the upload queued as the latest writer of every block it touches (block-level, 256 bytes,
  not page-level), none overwritten, no render target over them. `PS2X_HW_PENDING_SKIP=v`: 25.3M skips compared byte
  for byte, 0 differed; screenshots the same. Two alternating runs each (Saint Mark's spin, no MSAA): dense views
  ~89 -> ~98 fps, light views ~136 -> ~145.
- Done: masked UNPACKs in the VIF fast path (0x79 / 0x76, LCS's vertex streams, were half of all vectors): verified
  over 46.8M UNPACKs, the render worker ~0.5 ms less in dense views; fps within the runs' noise.
- Not the monitor: at 180 Hz with vsync, a cap of 120 alternates 1 and 2 refreshes a frame (5.5 / 11 ms) - only 180,
  90, 60 pace evenly; with VRR (vsync "Off, allow tearing") any cap does.

## Density and draw distance (2026-12-11)

The user asked whether the traffic and pedestrians were LCS's own or VCS's: LCS's own - VCS's module
(`vcs_world_detail.cpp`) is installed from the VCS-only override block, and none of its functions match LCS's code
(xmatch: the spawners, the car removal, CWorld::Remove - 0 of 7). `src/game/lcs_world.cpp` does it for LCS, found from the
script commands that set the densities:

| What | LCS | How |
|---|---|---|
| CarDensityMultiplier | `$gp - 0x1850` = 0x3D56A0 | SET_CAR_DENSITY_MULTIPLIER 0x01F0: the 0x195 block (0x20A4A0, jump table 0x3B80C0) case at 0x20C258 |
| PedDensityMultiplier | `$gp + 0xDEC` = 0x3D7CDC | SET_PED_DENSITY_MULTIPLIER 0x03E3: the 0x389 block (0x228618, table 0x3B8EA0) case at 0x22AA24 |
| Car spawner | 0x212A08 | the only reader of CarDensityMultiplier; times the zone's density (+0x150) and **0.8 at 0x3D9214** (VCS 0.7), read nowhere else |
| Ped spawner | 0x2ED880 | the only reader of PedDensityMultiplier; its other factors are constants in its code |
| LODDistMultiplier | TheCamera + 0x170 | CCamera::Process 0x28FAC8 at 0x291A8C: 70 / FOV, more above 55 m, at most 2, copied to +0x174 (GenerationDistMultiplier), then times **1.0 at 0x3D7578** (VCS 0x4887F8), read nowhere else |

Enhancements > World: **Traffic density** scales 0x3D9214 (every script's density the same way, 0 stays 0, never saved);
**Pedestrian density** scales PedDensityMultiplier on the ped spawner's entry only, the script's value put back at the
frame kick (missions and saves see their own); **Draw distance** scales 0x3D7578. `lcsworld` on the control channel
prints the settings, the factors and the pools in use; `LCS_WORLD=0` writes and hooks nothing.

Measured at Saint Mark's towards the centre (1440p, no MSAA, a 240 cap, 40 s to settle): original 79 / 86 fps, 54 cars
and 24-29 peds in use; traffic and pedestrians at 25% **111 fps**, 44 cars (the parked and mission ones stay) and 7
peds; draw distance 50% 84 fps with the same draws. From the Callahan Bridge 50 / 100 / 200% drew the same 1,422
draws, one far building more at 200%: the city's buildings are not scaled by it and the fog bounds the view, so the
setting goes 100% to 200%. Above 100% traffic / pedestrians need VCS's guards (the pools' free slots, cars removed in
view): not yet, so those go 25% to 100%.

## Stable frame rate (2026-12-11)

The user caps at 120 on a 180 Hz monitor; looking south from the Saint Mark's safehouse the game fell to ~80 fps
with visible stutter. A recorded play session (`session.py` in the scratchpad: the perf CSV plus position, camera
and stage times every 0.5 s; `build/session/play2`) showed the frame times **bimodal: 8.3 ms or 16.7 ms**, never in
between, while every stage stayed under 8.3 ms (render worker 7.4, GS stage 6.4, game 3.1 in the slow samples).

Cause: host-paced frames (docs/vcs-reference/PERFORMANCE.md 19). The host's frame starts the game's, and a tick that
finds a frame "on its way" besides the one about to be shown takes it for a backlog and starts nothing. In LCS's dense
views a frame takes longer from the game to the window than one host frame at 120 (game, render worker, GS stage in
sequence), so two frames are in flight in the steady state, and every other tick was dropped.

- **The user's second session with host pacing off** (`PS2X_HOST_PACED=0`, `build/session/play3`, 28 minutes at
  that spot): 120 fps throughout; 99.9% of frames 8.8 ms or less, none at 16.7 (before: p10 78, p50 82 there).
- Hidden runs rarely show it (the hidden window's frames are shorter); once, at a 120 cap paced: 10% of frames at
  16 ms, 109 fps; unpaced the same spot 120, p99 8.6 ms.
- The cost, `PS2X_RHI_STATS=1` (input to the frame taken by the window): 120 cap paced ~8.5-11 ms, unpaced ~16.7;
  60 cap ~one host frame more unpaced as well.
- Tried and dropped (runtime, reverted): counting only frames ready for the window as a backlog (a standing one-frame
  backlog at every cap: +8 ms); allowing as many frames in flight as the frame's build spans host frames (the build is
  measured to "ready", and a backlog makes the GS stage wait for queue room, which inflates it - the backlog then
  keeps itself); a deferred mode after two dropped ticks in 16 (switched on and off 118 times in a minute at 120 and
  added 16 ms frames). A right answer needs the pipeline's own latency without its waits; not measurable here yet.

**Display > Frame pacing** (`display.pacing`, `VCS_FRAME_PACING`, `vcs::setLowLatencyPacing`): **Smooth** (the
default) - the game keeps its own deadline; **Low input delay** - host-paced as before. In the launcher's settings
(the F2 menu is off).

**Characters native** (`vcs_hle_world.cpp`, LCS's lit image 0x0C4C7561EE07D961): the skinned peds' stage table 0x16
drawn natively like VCS's. LCS's skinning stage (0x2d28) has no short path: it always runs the software-pipelined
loop with the count raised to 6, so the padding vertices are skinned, written back and clip-tested skinned
(`skinCount`). `PS2X_HLE_VERIFY=1` at Saint Mark's: without it 2.51M fast packets all exact; with it 3.03M, ~200 off
in the last bits of STQ (3-8 ulp) and 1 in 2^24 of depth - the pipelined loop's operation order, not reproduced;
screen x / y exact, nothing visible. Uncapped at the slow spot (1440p, no MSAA, two runs each): **116 / 125 -> 164 /
159 fps**. `PS2X_HLE_LCS_LIT=0` puts that image back on the VU1.

## Sound: late and stuttering (2026-11-30)

The user: the sound comes late, and sometimes it sounds stuck. LCS's sound is the emulated IOP's SPU2, mixed into the
runtime's output queue (`ps2_audio_out.cpp`: a 60 ms target fill, +-0.5% resampling for drift, a 400 ms hard cap that
drops samples). `PS2X_AUDIO_STATS=1` over 40 s of play from the user's save, at three frame-rate caps:

| Cap | Produced (of real time) | Queued | Dropped / 5 s |
|---|---|---|---|
| 30 | 100-101% | 260-330 ms | 0 |
| 60 | 100-101% | 380-400 ms | 130-450 |
| 144 | 101% | 380-395 ms | 900-1200 |

The resampler at its +0.5% limit could not drain a 0.5-1% surplus: ~0.4 s of delay, and dropped samples (the
stutter), more of them at higher frame rates. The surplus is IOP time the runtime does not hand over: the emulated
IOP's RPC handlers (`yieldFromCall`, up to 2M cycles) and call-context waits run time of their own, and the game makes
its sound RPCs every frame. A first cap on the cycles handed over changed nothing. Now `advanceIopEeCycles` reads the
IOP's own clock (`IopSubsystem::iopCycles`) and gives it no cycles while it is more than 30 ms ahead of the wall clock
(`PS2X_IOP_LEAD_MS`; `PS2X_IOP_AHEAD=1` = before). After: 99-101% produced, 41-70 ms queued, 0 dropped, 0 underruns at
30 / 60 / 144, the resampler near 1.000.

## Dodo (2026-11-30)

The user: the plane cannot be flown, "it has no keys". LCS has vehicle models 198 / 199 (HELI, class 3), 200 (AEROPL,
class 4: the airport's) and 201 (DODO, class 4), and a car-class Dodo, 164 (GTA III's, short wings) - the one the
trainer's list has. Checked at the airport (`trainer spawn`, the keys from the control channel, `padstate` and the car's
speed / height): the game gets every key - W as Cross (0x4000), A as the left stick, keypad 8 / 5 (Lean forward /
back) as the stick up / down, R1 / L1 / R2 / L2, the right stick - and Dodo 164 never moves (0 km/h with any of them).
Pushed to 105 km/h (`trainer carspeed 40`) with the nose up it gains no height and slows to 56 km/h in 3.5 s: no engine
and no lift. The class-4 Dodo made with CREATE_CAR carries Toni standing on its wing. So the original game cannot fly
it; nothing in the bindings to fix. Flying would be a flight model of our own (a mod).

## Free camera (2026-11-21)

The user, for trailer shots of their own: the trainer's free camera (F6, or Back + LB; trainer > Camera), as VCS's
(`src/game/vcs_freecam.cpp`, docs/vcs-reference/TRAINER.md): W / A / S / D along the view, E up, Q down, the mouse
looks, Shift x4, Ctrl x0.25, Z / X zoom; speed 5-80 m/s; "Teleport player here"; off, `RESTORE_CAMERA_JUMPCUT` puts
the camera back behind the player. The player waits (the pad gives the game nothing while it flies).

How: VCS replaces CCam::ProcessSpecialHeightRoutines, called right after the active CCam's update. LCS's CCamera::
Process calls CCam::Process 0x27A380 and right after 0x287020 with the same CCam - the hook the direct mouse camera
already has ("Mouse camera"). There, while flying, `vcs::freecam::takeCamera` writes the CCam's Source (+0x1D0 and
its copy +0x1E0), Front (+0x1C0), Up (+0x1F0) and FOV (+0xE8) and returns without the original; the frame's matrix,
frustum, culling and streaming come from them. `vcs::freecam::Layout` holds those offsets per game (VCS's unchanged).
The game's own update still runs (a cutscene ends only when its camera has played its path, VCS's lesson).

Checked (`trainer toggle freecam 1`, `trainer freecam`): from Saint Mark's safehouse 2 s of W and 1.5 s of E at
20 m/s moved it 40.7 m and up 29.6 m, the mouse turned it; the picture followed (Portland from above, streamed in);
off, the view was back behind Toni in the room, the player where he was.

## Foot camera and walls (2026-11-16)

The user saw the foot camera inside walls / a column.

**What was found** (`VCS_CAMRES_LOG=2`, a courtyard at 1140, -242):
- **The game's own camera** pulls in at walls (its distance falls from 4.6 to 1.2 m). At a wall it also turns along
  it: its view was 15 degrees off the heading given.
- **The mouse camera** took only that distance. Standing on its own heading, lower and with the shoulder offset, it
  could end up past a wall.

**The fix** (`src/game/lcs_camwall.cpp`, `GameLayout::footCameraClear`):
- Once a frame the frame boundary chains **CWorld::ProcessLineOfSight 0x174538** (the weapons' 0x2B0BD0 is a jump to
  it), from the pivot over Toni to the camera's final place, 0.3 m past it. The test covers buildings and objects,
  with see-through surfaces included.
- The camera stands where the line is clear: in at once, out again eased, and never nearer the pivot than 0.9 m.
- The arguments were read from its calls (the instant-hit shot 0x2A59B4; CCamera's post-process 0x287020):

  | Register / slot | Argument |
  |---|---|
  | a0, a1 | from, to |
  | a2 | CColPoint (the point first) |
  | a3 | the entity hit (out) |
  | t0..t3 | buildings, vehicles, peds, objects |
  | sp+0, +8, +16, +24 (8-byte slots) | dummies, ignore see-through, ignore some objects, ignore shoot-through |
  | v0 | the hit |

- The chained call's stack arguments sit below a lowered sp (0x40), put back when it returns. The frame hook's
  `Chain` keeps sp, and `chainMore` runs the line test once a frame, then the trainer's calls. The vectors are at
  0x7FE00..
- `LCS_FOOT_WALL=0` turns it off, `LCS_FOOT_WALL_LOG=1` logs each hit. `LCS_CAMWALL_PROBE=1` fires lines 2 m out from
  the camera in ten directions instead (what is around it).

**What was tried before this:**
- **A 1 m margin** (for GTA's ~0.9 m near plane) put the camera in his neck in tight spots.
- **Moving over to the game's camera** when it pulled in: other cases still came from the camera's own height.

**Checked:**
- **A wall right behind him** (case A). Before, the camera stood on the wall's plane; now it is 0.3 m in front, with
  the same view.
- **Aiming at a wall.** Fine.

**A limit of the map, not of the camera.** In that courtyard one wall's visible geometry stands out past its
collision. The probes found nothing within 2 m but the far wall, and the game's own camera shows the same blur when it
comes near it, so no line test sees it. The camera can still show it close up there.

## Button prompts (2026-11-17)

The user: the menu's and the help text's buttons are the PS2's, and blurry. Enhancements > **Button prompts** (VCS's
setting, `enhance.prompts`, Original by default): the keys / mouse buttons bound, or a gamepad's buttons
(`src/game/lcs_prompts.cpp`, the atlas from `vcs_prompts` / `vcs_glyph_art`).

- **How LCS draws its buttons.** The expander of `~k~` (**0x2F8F58**, called by **0x2F91A0** = VCS FUN_003aff20 by
  xmatch; VCS's FUN_003afd78 itself is not in LCS) copies `C<configuration><ACTION>` (configuration: CPad 0 +0x7E) and
  turns ~T~ ~S~ ~X~ ~O~ into the characters 0xE0..0xE3, and ~L~ ~N~ ~R~ into colour codes. The font atlas (`font1`,
  256 x 256, a 16 x 16 grid of 16-texel cells from ' ') holds the buttons in its **last row: △ □ ✕ ○ ◀ ▼ ▶** (columns
  0..6). The pause menu's help bar draws textures `btn_cross_PSP`, `btn_triangle_PSP`, `btn_square_PSP`, `btn_L_PSP`,
  `btn_R_PSP`, `btn_up/down/left/right_PSP` (16 x 16; RwTextures of the frontend's dictionary, only while the menu is
  up: name at +0x10, raster at +0, 0x54 apart; the name table at 0x3C9DD8).
- **Known by content.** LCS names no texture upload by raster (VCS's world renderer does), so the renderer tags textures
  by a hash of their decoded pixels (`gsHwSetTextureTagger`: FNV-1a 64 over w, h and the RGBA words) - the font had 4
  texture keys in one session, one hash. The hashes came from `PS2X_HUD_DUMP` dumps of this disc (SLUS-21423).
  `gsHwSetTextureGlyphClassifier` gets each textured 2D primitive with its tag and texture coordinates: a font quad
  whose centre is in the last row's cells 0..6, or a tagged picture, is drawn from the glyph atlas.
- **Context.** The menu while the frontend's btn textures are in memory (a helper thread scans for their names), a
  vehicle while the player is in one (Cross is the accelerate key, Square the brake, R1 the handbrake), else on foot.
- **Sizes.** A keycap keeps its shape at the glyph's height: in text it grows into the spaces beside it (up to 3 x), on
  the help bar up to 1.6 x away from its words (left half to the left, right half to the right), smaller past that
  (`GSHwGlyphHit::dy`, added for it). First try grew every picture left: "Objetivo - Sí [SPACE]" covered "Sí".
- Checked (1080p, keyboard set): "Pulsa [W] para acelerar" in the car, the help bar's [Esc] Atrás, [Enter]
  Seleccionar, arrow keys, [Space], [Z] and the mouse for Zoom on the map page.

## The pause menu with the mouse (2026-11-17)

`src/game/lcs_frontend.cpp`, in VCS's menu module's place (`vcs::frontend::setDelegate`; vcs_input calls it). The
state, found by RAM dumps across pages and before / during / after the menu:

- **0x634610**: the page (1 Map, 2 Brief, 3 Game, 4 Stats; 5 Controls, 6 Audio, 7 Display; it keeps its value after
  the menu closes). **0x634BC4**: 0 on the tab bar, 1 inside a page. **0x3D9CB4**: 1 while the menu is up.
- Enter = Cross; Escape = Triangle in a page, Start on the tab bar (both Start and Triangle close the menu there).
- The mouse (the cursor over the menu's 4:3 area, as VCS's): a tab hovered gets the focus, clicked - focused already -
  is entered (D-pad steps toward it, one pulse of 60 ms with 60 ms gaps); a click below the tab bar is Cross; the right
  button goes back; the wheel moves a page's selection, zooms the map (R1 / L1). The tabs' boxes are measured on the
  Spanish game. `menustate`, `menumouse X Y [left|right|wheelup|wheeldown]` for tests; `LCS_MENU_MOUSE=0` keys only.
- **Inside a page** (2026-12-11, the user: the cursor only clicked, moving needed the keys): the rows come from the
  menu's own screen table (`lcs::options::menuPage`: the manager's +0x588 screen and +0x58C selected row, the table's
  x / y / alignment). Measured on the Display and Controls pages, a row at table (x, y) is drawn at x * 4/3,
  8 + y * 5/3 of the 640 x 448 picture; its band reaches halfway to the next selectable row, 16 px at most. The row
  under the cursor gets the selection (+0x58C written on the game thread at the pad read); a click on it is Cross on a
  centred row (alignment 3: Load Game, Screen position...) and **right** on a row with a value (alignment 2: options
  and bars - Cross does nothing on them); the wheel over a value row steps it (up right, down left), elsewhere it
  moves the selection as before; a click off the rows does nothing. Pages without rows (map, brief, stats) as before.
  The same table drives the screens a page opens: the save list (screen 58: slots at y 70..175, 15 apart, then
  Cancel) and its confirmation (28: No / Yes) - a save loaded with the mouse alone, checked hidden.
  Checked hidden: hover on Display / Game rows, Subtitles / Radar mode / Widescreen HUD by click, Brightness and the
  radio volume one segment a wheel notch. (The station on the Audio page also changes when the radio volume does,
  with the keys too: the game's own.) `menurows` prints the page's table.
- **The save menu** (2026-12-12, the user's report: at a save point the mouse only clicked). A save point's menu is
  the same machinery with screens of their own: titles FET_SG / FET_SAV in the table. The flow is:
  - 42: Save game / Cancel.
  - 44: the slots, 35 rows at y 70..175, then Cancel at 200.
  - 45: overwrite? No / Yes.
  - 48: saved, OK. Others are its errors (40, 41, 43, 46, 54, 56...).

  The tabbed menu's map page was the problem: the game leaves the page at 1 (Map) and the inside-page flag at 1, and
  the mouse was off on the map page. These screens are also drawn without the tab bar and at another scale: a row is
  at **50.7 + y * 4/3** of the 640 x 448 picture, not 8 + y * 5/3 (measured on screenshots of 42, 44 and 45).
  `lcs::options::saveMenuScreen` tells them apart by title, and on them the mouse:
  - takes the rows on that scale;
  - ignores the tab boxes, which lie where the help bar is drawn;
  - accepts a page with a single row (the OK screens).

  Checked hidden: the menu opened by ACTIVATE_SAVE_MENU (0x03DD, the script VM), then Save, slot 2, Yes and OK
  hovered and clicked with the mouse alone. The card copy was saved and the game went back to play.

## The pause menu's own table: screens, rows, actions (2026-11-17)

Found to see whether settings can live in the game's own menu (the user's question; the F2 menu or the launcher's Game
sheet otherwise). The menu is the series' classic frontend (GTA III / VC's CMenuManager), not VCS's item objects
(vcs-reference game-internals 6m): a static table of screens in the executable's data, rows with an action code each.

- **The screen table at 0x393A30** (found: the GXT keys `FEH_DIS`, `FED_BRI`... searched in the ELF, then the EE code
  that forms addresses in that range - lui / addiu pairs, a linear scan - all in 0x339A5C..0x342EF0): **0x116 bytes a
  screen** - its title key (8 bytes), then **15 rows of 0x12 bytes**: u16 action, char key[8] (GXT), u8 0, u8 the
  screen's own index, u16 x, u16 y (PSP units, 480 x 272), u16 alignment (2: the label right-aligned at x with the
  value at x + 12; 3: centred, no value). Screens: 0 STA, 1 LOA (Game), 2 BRI, 3 CON, 4 AUD, 5 DIS, 6 LAN, then the map
  and the save / load / memory card screens.
- **Display (screen 5)**: Brightness 0x0D (y 40), Subtitles 0x0B (60), Widescreen 0x0C (80), Radar mode 0x28 (100),
  HUD mode 0x29 (120), Screen position 0x1D (140, align 3) - six of fifteen rows; the help bar starts near y 200, so
  three more rows fit (160, 180, 200). **Audio (4)**: Music 0x0E (40), SFX 0x0F (60), radio station 0x11 (100) - y 80 is
  free, the station logos fill the rest.
- **Drawing, `FUN_00339fe0`** (DrawStandardMenus): each row's label is `FUN_00332e68(text table, row key)` (CText::Get);
  its value comes from a switch on (action - 5) that picks a GXT key from the option's global (Subtitles `gp+0x1c98`,
  Widescreen `gp+0x1c9a`, Radar mode `0x3d08f8`...) and draws it at the row's x + 12. An action the switch doesn't know
  draws its label only. Brightness (0x0D), Music (0x0E), SFX (0x0F) draw bars further down (`sVar3 == 0xd/0xe/0xf`).
- **Input, `FUN_00340b80`** (ProcessUserInput): the manager (`piVar16`) +0x588 the screen, **+0x58C the selected
  row**; up / down skip label rows - **0 and 1** as seen in play (2026-12-11: the save list's title is 1 and skipped, its slots are
  0x19 and visited; this line said 0 / 0x19 before); left / right / Cross switch on the action - an
  unknown action does nothing.
- So a row of our own is possible: a free slot of a screen's table (guest RAM, written at boot), its text through the
  GXT lookup, its left / right handled by `lcs_frontend` (it knows the screen and row from the manager). Its value has
  no drawing of its own: the label would carry it, or a value row (action 0, a label the cursor skips) beside it.

## Our settings in the pause menu (2026-11-17)

`src/game/lcs_options.cpp`, from the table above (the user's wish: the F2 menu off, what matters in play in the game's
own menu, the rest in the launcher's Game sheet):

- **Rows**: Display becomes Brightness, Subtitles, **Aspect ratio** (in the PS2's Widescreen row's place - the port
  keeps that option off), Radar mode, HUD mode, **Widescreen HUD**, **Frame rate cap**, Screen position (y 40..180);
  Audio gets **Master volume** in its gap at y 80 (Music, SFX, ours, the radio station). Written into the table at the
  first frame kick, and again whenever the table shows the original rows. RAM only: nothing reaches a save.
- **Text**: our rows are 0x0B (Subtitles) rows whose keys are ours (`LCSASP`, `LCSHUD`, `LCSFPS`, `LCSVOL`):
  CText::Get (0x332E68, hooked) gives their labels, and the Get right after one of them (the Subtitles value's keys,
  0x3D8D50 / 0x3D8DA8) gives the setting's value. Written into 0x7C000 (EE kernel RAM no one uses) in the font's code
  page: capitals, Latin-1's accented capitals 0x40 lower (Á 0x81, Í 0x8D - read from the disc's GXT, whose
  ENGLISH.GXT holds the Spanish text on the user's disc). The language is the menus' (`ui.language`).
- **Input**: the menu's input (0x340B80) is hooked for its manager (a0); on one of our rows `filterPad` (the frontend
  delegate's, after the menu's own buttons) takes left / right / Cross and the left stick's x away from the game -
  they would turn the subtitles - and steps the setting (choices wrap, the volume by 10 between 0 and 100); the
  change is applied on the main thread (`settings::set`, as the F2 menu did).
- Checked (hidden runs, Spanish and English): each row steps both ways, the subtitles stay as they were, the station
  row still works below ours. A setting fixed by the environment (the test tools pin `VCS_FPS=30`) does not change.
- **Quit game** (2026-12-11, the user: the game had no way out but Alt+F4): a fourth row on the Game page (screen 1,
  y 160, centred like Load / New / Delete), key `LCSQUIT`, action 0x7E - one the menu has no case for, so its drawing
  shows the label only and its input does nothing (up / down visit it). Cross on it (Enter, a click) arms it - the
  label reads PRESS AGAIN TO QUIT - and a second Cross within 4 s quits through `platform::requestQuit`, Alt+F4's own
  path (the window's close); leaving the row disarms it. Checked hidden with the mouse and with the keys.
- **F2** is off by default (`ui.f2_menu`, Advanced > Menus; the launcher turns it on); `LCS_MENU_ROWS=0` leaves the
  game's menu as it was.

## Pending (the user's checklist, 2026-11-17)

In the order agreed with the user (most likely to break play first). VCS has each of these; on LCS none is done.

- [ ] **Above 30 fps**: what counts frames instead of time - [x] particles (2026-11-17, "Above 30 fps: particles"),
  effects (`vcs_effects_timing`: lightning, clouds, shake, ped fade...), [x] mission meters (2026-12-12, "Mission
  meters above 30 fps": Smash and Grab, Rollercoaster Ride; the rest of the survey's leads unread), physics / music timing, the scripted cutscenes stuck on "Loading..." at 60 fps
  (`vcs_script_fixes`). Expected to break missions as the user goes on.
- [x] **The pause menu with the mouse and keyboard** (2026-11-17, `lcs_frontend`): Enter / Escape, tabs by click,
  the wheel and the buttons in pages, the map's zoom. Still to do: hovering a page's options, sliders by dragging,
  the map dragged.
- [x] **Button prompts by device** (2026-11-17, `lcs_prompts`): the font's glyphs and the help bar's pictures. Still
  to do: words in the help text ("joystick analógico izquierdo") are the game's.
- [ ] **Sound**: still the emulated IOP; [x] its delay and stutter (2026-11-30, "Sound: late and stuttering"); VCS's native sound driver and the music / effects levels
  as settings (`vcs_sound`, `vcs_volume`).
- [x] **World options** (2026-12-11, "Density and draw distance"): traffic / pedestrian density 25-100%, draw distance
  100-200%. [ ] Above 100% density (the pool guards).
- [x] **The trainer**: story missions (2026-12-05, "Missions" under "The script VM"). [ ] Side jobs. [x] The free camera (2026-11-21, "Free camera").
- [ ] **Saves**: save / load in different places, checked.

The user's next list (2026-12-12), in their order:

- [x] **The mouse in the save screen** (2026-12-12, "The pause menu with the mouse": the save menu).
- [x] **Trainer: Toni's clothes**, changed at any time, and **saving anywhere** (2026-12-13, "Outfits and saving
  anywhere": on foot and outside missions for the save).
- [x] **The rain** (2026-12-12, "Rain above 30 fps"): a frame-rate bug - it came in bursts above 30 fps; fixed.
- [ ] **Reorganise the pause menu** (the Quit game row, commit ffff948, waits for this).
- [ ] **A start menu like San Andreas'**: see whether one can be added.
- [ ] **Distant textures**: in some areas they load late or not at all when passing by (streaming).

## Tools for LCS debugging

- `tools/xglobal.py --vcs-lcs 0xADDR...`: a VCS global's LCS address, from the code around its uses (votes).
- `tools/mipsdis.py ELF LO HI`: a small MIPS listing (no capstone). `tools/stepscan.py`: the time step's compares /
  clamps. `tools/xpatch.py`: VCS's instruction patches looked for in LCS (fails where the code generation differs).
- Control channel (`tools/gamectl.py`): `eethreads` (the EE kernel's threads: status, wait, pc / ra), `streamstate`
  (native streaming: reads, polls, waits, pending per channel), `padstate`, `peek` / `peekf`.
- `PS2X_PAD_TRACE=1`: every change of the pad report; `LCS_CHECK_SECTORS=1`: the world sectors' entity lists checked.
- `LCS_CHECK_LISTS=1`: 0x31E820's lists followed first (a list that never returns to its head logged with the guest
  call chain; every 100,000th walk's chain too). `LCS_CHECK_READS=1`: each streamed model file compared with the disc
  before conversion. `PS2X_TRACE_IOP_WRITES=1`: the IOP's writes into EE memory. `VCS_STREAM_SYNC=1` /
  `VCS_STREAM_DELAY_MS=n`: native stream reads done at once / slowed (experiments).

- `LCS_HWBP=<guest addr>[,<guest addr>]`: hardware write breakpoint on EE RAM in every host thread (Windows) - the
  writer's thread and RIP (`exe+0x...`; vcs.exe has no symbols for the runtime, read the code with llvm-objdump).
- `LCS_TRACE_ALLOC=1`: the heap's large-block path, the OOM handler and the vector push, on entry.
- `VCS_STREAM_TRACE=1`: every stream read (channel, dest, LSN, bytes, caller).
- **The stall report** (2026-11-19, `src/debug/watchdog.cpp`; off with `VCS_STALL_REPORT=0`): the user's game froze
  in a rainy night fight (the picture stuck, F3 and the trainer alive), started without the launcher - so no log. Its
  F4 recording showed the game thread nearly idle (0.07 ms a frame, 0 draws, VBlanks going on): a guest wait, not a
  loop. Now no game frame for 6 s writes `<data>/logs/stall-<time>.txt` (and a `[stall]` line to the log): VBlanks
  since the frame (going on: the EE runs, its threads wait; none: the game thread held in host code), the F3 game
  state, four EE / IOP snapshots a second apart (threads with status / wait / pc / ra, semaphores, event flags) and
  every host thread's stack, symbolised, at +0 / +3 s (Windows). At most three a run; `tools/report.py` zips the
  newest three. Checked with the rig's `pause on` (12 s): "the EE stands still", the game thread in
  `vcs::rig::onGameFrame` / `SleepEx`. A 15-minute hunt (rain, night, M60, burning cars; the wanted level held down
  by the card's mission) did not freeze.
- **The rig's `player` was VCS's** (2026-11-21, found by tools/trailer.py): it read the player from 0x4E4910 and the
  mission flag from 0x4CD3E7 (VCS) and answered "no player"; now 0x408E40 / 0x3D9C29 (the trainer's). **Still VCS's:
  the F3 game-state panel** (`src/debug/game_info.cpp`: player, camera, clock, pools, scripts - "no player ped yet"
  in LCS, and the stall report's game state with it) - to port with LCS's addresses. The trainer's are right
  (`lcs_trainer.cpp`: the vehicle pool 0x3D5AEC, 0x780 a vehicle).
- `tools/eedecomp.py ADDR...`: works on the `lcs` Ghidra project (Ghidra / JDK in `build/ghidra-tools`, set
  GHIDRA_HOME / JAVA_HOME).

## Log

- 2026-11-14: tree copied, tools pointed at SLUS_214.23 / `game/lcs`, Ghidra + analyzer run, overrides found.
- 2026-11-14: legal screen (movies skipped) -> loading screen (runtime heap) -> intro cutscene and gameplay (LCS
  stream protocol, 0x20CE98).
- 2026-11-14: independent identity (docs/DECISIONS.md, phase 1): `lcs.exe`, `lcs.ini`, `LCSLauncher`, data in
  `LCSRecomp` (the launcher's own backups had still pointed at `VCSRecomp`), VCS docs to `docs/vcs-reference/`.
- 2026-11-14: controls - the bindings on with LCS's addresses (`vcs::input::GameLayout`): keys, gamepad, mouse
  (as the right stick), the Driving keys (checked: W walks; F enters the car; W accelerates, A steers). Found the
  intermittent hang when the intro cutscene is skipped. `tools/xglobal.py`.
- 2026-11-15: the skip hang fixed (step 5 above): the runtime's RPC / TLS pools moved out of LCS's streaming memory.
- 2026-11-15: full speed (60 vblanks / s, was 23): ThinLTO, textures keyed by content, VU1 microcode compiled.
- 2026-11-15: a hang while driving to Chinatown (the user's report): `[guest-branch:missing-target] ... JAL
  target=0x1833c0`, thread 1 dormant - a function only called directly (from 0x17ED2C) that Ghidra left out. Every
  `jal` target and every code pointer in the executable checked against the map: that was the only one outside a
  mapped function (0x200C00's caller is data; 0x151040 / 0x3601BC are an epilogue and alignment). Added to
  `game/lcs/manual_functions.csv`.
- 2026-11-15: frame rate above 30: VCS's frame-rate module at LCS's addresses, the step floor and two dead-branch
  patches; 60 / 144 checked against 30. Uncapped ~130 fps.
- 2026-11-16: the trainer (F5): weapons - any weapon, the cheats' sets, remove, unlimited ammo, no reload
  ("Trainer").
- 2026-11-16: the trainer's other pages (player, vehicles, teleports, world) through the game's script VM, found
  for it ("The script VM").
- 2026-12-11: frame pacing as a setting (Smooth by default: 120 held where host pacing dropped to 80); the
  characters drawn natively (~30% more frames in dense views) - "Stable frame rate".
- 2026-12-11: the pause menu's rows with the mouse - hover selects, click acts, the wheel steps values.
- 2026-12-11: Quit game in the pause menu's Game page.
- 2026-12-11: the ammo count / a mission bar's label no longer go to the left edge with a subtitle up.
