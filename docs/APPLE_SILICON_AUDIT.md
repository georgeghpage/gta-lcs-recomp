# Apple Silicon engineering audit

Phase 0 · 15 December 2026 · [v0.1.7, 271eb79](https://github.com/emptystill/gta-lcs-recomp/tree/271eb7912b51c60262b80a98419d9e214f8653e2) · USA SLUS-21423 v1.01

**Investigate the lifetime of large multisample targets first.** In the [M2 measurements](APPLE_SILICON_BASELINE.md), the 60 FPS configuration with a 1440p output and original internal scale delivered 60.0 FPS over the comparison window. Matching internal resolution to 1440p with the same sample setting delivered 15.1 FPS. A 4× color attachment measured 2560×4731. Host submission spent long intervals off CPU. We have evidence of pressure and backpressure, insufficient evidence to attribute the entire gap to a particular pass, driver wait or temperature.

The original-scale path already reuses most decoded textures. The next CPU experiment should target repeated transfer identification. Keep the existing ARM64 compiler, Metal backend, two in-flight frames, guest timing and compatibility switches until matched comparisons justify changes. No engine change is implied by these observations.

## What runs on each thread

Paths below use `lib/` for `third_party/PS2Recomp/ps2xRuntime/src/lib/`. The game and launcher have independent renderers.

```mermaid
flowchart TD
  ISO[(User disc)] -->|build only| REC[PS2Recomp and vu1_recomp.py]
  REC --> CPP[Local generated EE and VU1 C++]
  CPP -->|Apple Clang and ThinLTO| EE[ARM64 game thread and EE scheduler]
  ISO -->|mapped sectors| IO[Native stream reader]
  IO -->|channel completion| EE
  EE -->|SIF| IOP[IOP modules and SPU2]
  IOP --> AUDIO[48 kHz stereo queue and SDL3 callback]
  EE -->|RSL draws and VIF1 kick| DMA[DMA chain snapshot]
  DMA --> RW[RenderWorker parses VIF1 and UNPACK]
  RW -->|MSCAL| H{Recognized image and stage?}
  H -->|yes| N[Native world or lit draw, C++ clipper or GIF]
  H -->|no or disabled| V[Compiled VU1 or interpreter]
  V -->|XGKICK PATH1| GS
  N --> GS
  RW -->|DIRECT PATH2| GS
  EE -->|GIF DMA PATH3| GS
  GS[GsStage ordered GIF and GS state] --> HW[HwBackend records draws and resource commands]
  HW <-->|CPU VRAM, CLUT and content keys| T[Texture cache and creation helpers]
  HW -->|queued frames| EX[Main thread RhiExecutor]
  EX --> PR[Presenter, HUD and UI]
  EX --> RHI[rhi::Device]
  PR --> RHI
  RHI --> M[Metal render and blit encoders]
  M --> GPU[Apple GPU, drawable or offscreen target]
  RHI --> O[D3D11, Vulkan or null on supported builds]
```

1. **Build and launch.** `tools/build.py`, `tools/recompile.py`, `game/lcs/` and `tools/vu1_recomp.py` produce local code from the disc. CMake builds C++20 with Ninja. `src/main.cpp` validates and stages the executable, sets up settings and defaults to the hardware GS. `src/game/lcs_overrides.cpp::applyLcs` registers LCS hooks. Translated MIPS functions execute on ARM64. EE addresses, registers, scheduling, exceptions, VBlank and peripheral protocols still matter. A guest function can yield and resume via the table, so intercept at entry or replace the complete operation.
2. **Submission.** The game's scene traversal and Leeds RSL code still produce packets. `frameKick` at 0x212810 (VCS 0x2723E8) marks game frames and snapshots HUD context. `lib/ps2_memory.cpp` gathers VIF1 data and posts owned batches. `lib/ps2_render_worker.cpp` has a mutex/CV queue, default one frame ahead and 65,536 item bound, then a 64 MiB single-producer/single-consumer ring with 64-byte alignment to the GS stage. FP control follows the job. Guest reads can fence. Only three known FIELD-only CSR sites bypass that fence in LCS.
3. **Vector processing.** `lib/ps2_vif1_interpreter.cpp` retains TOP/ITOP, double buffering, mask/cycle handling, MPG, DIRECT continuation and UNPACK. Masked fast loops already exist (52858bd). `vu1MscalInternal` calls the registered handlers in `src/game/vcs_hle_world.cpp`. The shared name is misleading. These run for LCS, including rigid models, reflection passes and skinned characters (37f3fe5, 71f6ad5, e8c2a4d). Native paths include CPU culling and clipping, GPU vertex transforms and packed kicks. Unknown programs still reach the VU callback. `lib/vu/ps2_vu1_core.cpp` checks resident code for compiled pieces and retains the interpreter. Zero fallback for the world packet counter does not imply zero VU1 work elsewhere.
4. **GS and geometry.** `lib/gs/gs_hw.cpp` separates recording (`HwBackend`) from playback (`RhiExecutor`). It tracks GS state and framebuffer aliases, merges consecutive compatible primitives, records persistent meshes by key and per-draw constants, and copies transient vertices into the frame. The mesh limit is 12,000 entries. Eviction sorts ages and targets the oldest quarter, sparing the current frame. The queue recycles frames. Native strips still issue individual draws. The RHI has direct and indexed draws without an instance count or indirect/compute interface. The VCS RSL replay hooks in `vcs_overrides.cpp` are absent from `applyLcs`. Copying those addresses would be unsafe.
5. **Playback.** The main loop in `lib/ps2_runtime.cpp` pumps events, takes queued frames through `UploadFrame`, composites through `src/render/presenter.cpp` and submits through `src/rhi/rhi.h`. GS blending, depth, scissor, feedback copies, trails and HUD order survive playback. `src/rhi/CMakeLists.txt` builds Metal with ARC on macOS, D3D11 on Windows, Vulkan by default on Linux and optionally Windows, and a null backend for CPU diagnostics. Their shader inputs are MSL, DXBC and SPIR-V respectively. Null readback is zero and cannot establish visual parity.

## Resource and synchronization findings

### Metal

- `src/rhi/metal/rhi_metal.mm` keeps two frame rings in 8 MiB chunks. Dynamic updates copy into a CPU shadow and a fresh shared slice. Later draws can restore an unchanged buffer after ring reuse. Static buffers persist. Sampled textures use shared storage and initial data can use `replaceRegion`. Render targets and MSAA textures use private storage. Updates use staging and ordered blits. Command buffers retain referenced resources. A completion handler releases the frame semaphore. A third ring would add memory and potentially latency. Measure semaphore wait separately before changing depth.
- `bindPass` already keeps matching attachments bound. Metal suspends rendering for certain blits and resumes with loads. Color/depth stores preserve contents. `readable` resolves dirty MSAA targets on demand, `resolveTexture` uses store-and-resolve, and self-sampling takes a copy. `readTexture` allocates staging and calls `flushAndWait`. This is a synchronous readback risk for captures and some HUD paths. Its frequency in ordinary play is unknown.
- `rtFor` enforces at least 512 guest rows. Draw/clear scissors and upload extents can request more. `growRt` preserves maxima and copies or rescales the old image. Dropped sizes may be reused, up to eight spare colors may be retained, and `depthFor` also retains maxima. The recorder's `recentRows` trim concerns alias tracking, separate from physical texture sizing. The log proves a tall target persisted across samples. It cannot identify the first command that grew it or which rows are dead. **Do not clamp to 448 or 512.** Trace extent requests by reason, FBP, sample count, dirty rect and subsequent readers. Shrink only at a proven discard or full redefinition, with hysteresis to avoid churn.
- For tile memory, first eliminate redundant full-surface resolves by tracking last writer and actual readers. Keep feedback, transparency, depth reuse and MSAA reloads as barriers. Only use memoryless attachments for a single pass with no subsequent load/store requirement, as specified by [Apple's load/store guide](https://developer.apple.com/documentation/metal/setting-load-and-store-actions/). Test private heaps only after measuring allocation churn and proving nonoverlap through GPU completion. Shared staging suits CPU writes. Managed duplication has no demonstrated benefit here. Argument buffers and explicit residency become useful candidates once a stable material set can amortize binding costs.
- A Metal 4 trial would require a separate command allocation, synchronization and residency strategy. Keep the macOS 13 path and test CPU encode time, GPU span, memory and tail latency against it on compatible hardware before considering migration. See [Apple's Metal 4 core API](https://developer.apple.com/documentation/metal/understanding-the-metal-4-core-api).

### Textures and memory

- `UploadImage` discards empty headers, hashes whole transfers in four lanes, checks page generations and then checks queued block writers (a3735d1). Overlapping targets and partial writes require the ordered path. `deferUpload` pools data buffers, tracks 256-byte blocks, retires overwritten writers and materializes dependencies on demand. It flushes above 16,384 records or 64 MiB payload. Queue length includes retired entries behind a live front. The payload counter excludes vector capacities and metadata.
- `bindTextureUncached` first checks for the closest covering render target. Other keys include GS layout, TEXA, CLUT and content or page versions. LCS enables cross-format content keys for transfers such as CT32 supplying T8. A last-bind shortcut, 4,096-entry memo and 3,000-texture age cache already exist. CPU decoding on a miss precedes optional helper creation on Metal. The main thread can wait for a helper. This is partial asynchrony. The baseline has very few misses despite heavy IMAGE traffic.
- First CPU prototype, after instrumentation, would store a monotonic pending ID with the last whole upload. Revalidate ID, format, complete geometry, size, live coverage, latest writer for every block, absence of target overlap and byte equality before bypassing the hash. Never retain deque pointers or use a guest address alone. Compare every decision against the current path in shadow mode including palette changes, partial overwrites, wrap, retirement and alias transitions. Count compared bytes and failed probes too. Drop the experiment if misses cost more than hits save.
- Longer term, assign generation-tagged raster IDs at verified LCS load/free hooks and index immutable texels separately from palette, sampling and format variants. Dirty blocks invalidate dependent views. Freeze source bytes and palette for bounded decode jobs, publish only matching generations and batch independent uploads before first use. Preserve synchronous fallback for late jobs and all dynamic/feedback sources. Budget CPU payload, pending bytes, GPU allocations and retired resources separately. Evict cold unpinned entries after command completion. Optional HD packs can use KTX2 with offline ASTC variants or Basis transcoding after measuring size, decode cost, tool licensing and fallback quality. Preserve original assets and RGBA8 behavior, especially alpha and indexed HUD edges. Existing HUD packs are a separate option.

## Compiler, shader, streaming and audio audit

| Area | Verified implementation and decision |
|---|---|
| CPU | `ps2xRuntime/cmake/ReleaseMode.cmake` selects Apple M1, ThinLTO, FP contraction off and no strict aliasing. Precise sse2neon operations are enabled in `third_party/PS2Recomp/CMakeLists.txt`. Preserve VU rounding and NaN behavior. No sampled evidence singles out SIMD. Compare compiler output in the generator or shared helpers only after identifying a hot loop. Require scalar/reference comparisons for any NEON change. |
| PGO | Generation and consumption flags exist. `tools/build.py::train` runs VCS-oriented `bench.py` and `scenes.py` with unchecked subprocess results. Raw profiles can survive failed scenarios. Replace training inputs with validated LCS runs, reject failures and stale input hashes, and compare on a held-out route. No PGO gain established. |
| Shaders | `src/render/CMakeLists.txt` generates 39 Metal headers, including seven GS sample modes × two blend output forms × two depth forms. `tools/hlsl_msl.py` invokes glslang, the dual-source SPIR-V patch and SPIRV-Cross with explicit bindings. The backend compiles MSL 3.0 with safe math, caches functions by source pointer, depth states and pipeline variants by attachment configuration within each pipeline. GS draw pipelines have their own state keys. No explicit Metal binary archive. Time library creation and lazy PSO misses separately before prewarming frequent keys. Key optional archives by device, OS, shader digest and options, and fall back on rejection. |
| Converter | DXC → DXIL → metallib could move source compilation out of startup. It adds tools, binding translation and a second artifact matrix. [Apple's converter requirements](https://developer.apple.com/metal/shader-converter/) include Xcode on Mac and Tier 2 argument buffers with restrictions on older targets. The current Command Line Tools build and macOS 13 floor matter. Compare clean build time, cold and warm launches, first draw stalls, dual-source output, depth and image parity before adopting it. |
| Streaming | `src/game/vcs_stream.cpp::installStreamHooksAt` uses LCS addresses and success code zero. A detached FIFO reader copies mapped ISO data to guest RAM, with pending counters, poll and wait per channel. The deque has no explicit capacity. The poll path can wait up to 20 ms under its configured condition. Aggregate read time excludes queue delay and in-game conversion. No proof of a storage limit. |
| Memory | Keep 32 MiB guest addressing, runtime heap 0x40000–0x6BFFF and RPC/TLS relocation starting at 0x6C000. Earlier overlaps corrupted streaming. `lcs_world.cpp` changes density factors and the LOD multiplier. It cannot expand the underlying pools. The documented building visibility tests showed limited effect. |
| Timing | Smooth uses the game deadline. Low input delay uses host pacing. Do not infer simulation correctness from a cap. Recent fixes cover wheel resistance, mission meters, rain, particles and effects. Keep original timing and compare events per game second before interpolation. Respect the snapshot boundary and leave guest mutation on the game thread. |
| Audio | LCS keeps emulated IOP modules and SPU2 via `retireIop(false)`. The native movie player uses FFmpeg. `lib/ps2_audio_out.cpp` feeds a 48 kHz stereo SDL3 callback with drift control. IOP lead is limited (b51f431). `vcs_sound.cpp` and `src/sound/libsd` offer a model for RPC, voice and stream scheduling, with game-specific tables. CoreAudio or miniaudio would change the output layer without removing IOP work. Prefer SDL3 until callback delay is isolated. Validate radio, cutscene sync, loops, pan, attenuation and underruns against reference recordings before changing mixing or positional audio. |

## Ranked implementation plan

Impact is an estimate of opportunity in the named workload. Cost, risk and ongoing maintenance use low, medium and high. Ordering favors information and reversible changes.

| Rank and phase | Experiment | Expected impact | Cost | Risk | Maintenance | Mac benefit | Other platforms |
|---|---|---|---|---|---|---|---|
| 1 · 0–1 | Separate worker, GS, host wait, completed GPU time, pipeline misses and target memory | High diagnostic value | Low–medium | Low | Low | High | Shared CSV, Metal-specific counters |
| 2 · 1 | Attribute tall surfaces, track resolves and retire dead large spares after completion | Potentially high at native resolution | Medium | High for content loss | Medium | High | Shared GS, validate every backend |
| 3 · 1 | Check exact queued repeats before hashing, behind a switch | Medium GS CPU opportunity | Medium | Medium | Low | Medium | Shared GS |
| 4 · 1 | Trace first-use PSOs and prewarm only recurring expensive variants | Medium startup or hitch potential | Medium | Low | Medium | High | Preserve HLSL |
| 5 · 1 | LCS-specific PGO corpus and allocation profiles | Unknown CPU gain | Medium | Low | Medium | Medium | Shared tools |
| 6 · 2 | Shadow opaque RSL submissions and measure compatible runs | Potentially high in dense streets | High | High | High | High | Portable direct draws first |
| 7 · 3 | Bounded host prefetch and byte-budgeted residency | Unknown until route stalls correlate | Medium | Medium | Medium | Medium | Shared reader |
| 8 · 4 | Optional enhanced quality path | Image quality, extra GPU cost | High | High | High | Device dependent | Separate capability switches |
| 9 · 5 | Save, mission, audio, thermal and release validation | Compatibility and reliability | High | Low | Medium | High | All release platforms |

**Measurement gates.** Append existing worker and GS busy samples to CSV. In stats mode time semaphore acquisition, readback waits, CPU encoding and PSO creation separately. Collect [completed Metal timestamps](https://developer.apple.com/documentation/metal/mtlcommandbuffer/gpuendtime) asynchronously, tracking all command buffers per host frame including readback splits. Record missing timestamps explicitly. Do not serialize the GPU to measure it. Compare equal verified scenes and settings, with repeated interleaved runs on a suitable test machine. Log thermal state, energy, RSS and Metal allocation high-water marks. Check distributions including failures, alongside picture and game-state diffs. Reject a change that shifts work into stalls or changes output.

**Opaque submission design.** Find LCS sector and mesh call sites by tracing their emitted DMA spans and matching the VCS reference structurally. Begin with a read-only shadow list of object generation, bounds, transform, LOD, mesh, material, texture generation and ordered dependencies. Compare against current native draws before suppressing a packet. Preserve GS registers, VU side effects and original fallback for any unknown span. Count adjacent equal-state opaque repeats for lights, trees, benches, fences and building sections. Reuse persistent vertex buffers, introducing indexed formats only when savings justify conversion. Instance compatible consecutive draws without sorting across barriers. Reject alpha, feedback, clip uncertainty, clears and order-sensitive depth. GPU frustum culling and indirect command buffers require proven stable visibility data, explicit residency and a CPU fallback. Defer compute skinning until character packet differences are resolved.

**Streaming design.** Keep demand reads ordered per channel. Put speculative requests in a separate bounded host cache keyed by disc identity and sector range. Prioritize visible misses, then a velocity-projected corridor and adjacent camera sectors, cancelling stale jobs on teleport, cutscene or load. Never prewrite speculative guest data. Use byte and request caps, stop speculative work on pressure, service demand via the original path, and measure queue, copy, conversion and first-visible times separately. Add LOD hysteresis only to validated visual objects. Never change collision streaming, mission availability or save layouts.

**Enhanced mode.** Preserve original defaults. Evaluate spatial MetalFX on a separate scene surface before native HUD composition after checking feedback coordinates. Keep existing Retina, aspect, MSAA and HUD controls. Temporal scaling needs motion, depth and disocclusion handling. Gate optional shadows, AO, normal/roughness maps, reflections and HDR on reliable scene data and a measured GPU budget. Leave trails and transparent order intact. No Metal 4 or shader converter migration is warranted by this sample.

## Provenance and limits

The root README still describes 0.1.4. Use VERSION, the build stamp and [0.1.7 notes](releases/v0.1.7.md) for this checkout. Recent fixes affect the safehouse after load and mission start/return, both regression priorities. The [upstream issue list](https://github.com/emptystill/gta-lcs-recomp/issues) listed #9 “Bugs”. Its body could not be verified. No link to the observed stalls is established.

[LCS notes](LCS.md), [decisions](DECISIONS.md), [runtime patch history](PS2RECOMP_PATCHES.md), [macOS](MACOS.md), [Linux](LINUX.md), [launcher](LAUNCHER.md) and [trailer tools](TRAILER.md) provide context. The [VCS rendering plan](vcs-reference/RSL_SUBMISSION.md) and [performance history](vcs-reference/PERFORMANCE.md) describe a related executable. Their timings and addresses cannot establish LCS behavior. The same caveat applies to Fort Baxter results in the Mac notes.

Use the existing build steps in [MACOS.md](MACOS.md) on a suitable build host. The cached build here is Release ARM64 ThinLTO, Apple Clang 17, macOS 13 deployment target. The launcher workflow covers packaging and self-test rather than gameplay. Retain GPL-3.0 notices and source-only distribution. Keep the disc, extracted data, locally generated code, saves, captures and profiles out of releases and Git.
