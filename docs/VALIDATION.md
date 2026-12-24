# Validation

## Original binary validation

The original game-tested hashes are recorded in `upstream.json`. The source was reorganized for publication and received license headers; the batching algorithm was not changed during repository preparation.

Platform: RTX 5090, Ryzen 7 9800X3D, 3840×2160, game 1.17.2 / calibrations 1.17.3, RT Maximum, offline ME3 session.

A fixed Four Belfries view was sampled in original/batched/original/batched order, with every-frame vegetation updates. The original runs were 28.65–29.09 FPS; batched runs were 53.17–53.93 FPS. Combined averages were 28.88 and 53.54 FPS. Normal FPS captures did not have the add-on's GPU timestamp capture active.

Other views and weather transitions gave different results, including substantially higher FPS. The slower state was not reproduced in every later visit, and rain was not established as its cause. Do not compare separate scenes as a controlled performance experiment.

Short movement/camera checks reported no visible changes. This does not establish correctness in all areas or long sessions.

## Standalone GPU test

`tests/native_batch_test.cpp` compiles the canonical batching implementation with a small device adapter. It compares 32 batched and serial refits at matching GPU addresses using 614,400 serialized bytes, and checks:

- Nonoverlapping placed resources, alias rejection and re-enabling after alias destruction.
- Repeated destinations and input transitions as flush boundaries.
- Scratch reuse and an intentionally blocked GPU submission preventing in-flight reuse.
- Device health and DirectX debug-layer errors when the layer is installed.

The original output is retained in [original-gpu-test.txt](original-gpu-test.txt). Its zero-error debug-layer result applies to the standalone test, not to the running game.

## Rebuilds

Publication preparation verified the pinned integration patch on a fresh checkout, source/package hygiene, and packaging with the original tested binaries. The first local full build was interrupted during native compilation. The GitHub Actions workflow now records fresh compilation, CPU-policy and package checks separately; a hosted CI pass does not imply a new GPU or in-game test pass.

A successful build or standalone test does not prove that a newly built runtime is interchangeable in every game scene. Record compiler/SDK versions, run the test, and perform an offline in-game smoke test before publishing changed binaries. The public package manifest distinguishes original tested hashes from rebuilt artifacts.

## DLL loading integration test

Starting with 1.0.3, CI also executes `runtime_load_test.exe` against the built DLL using the D3D12 WARP software adapter. The host executable is outside the package directory and has no ReShade configuration. The test checks DLL-local settings, all batching exports, the built-in RT Pass Probe add-on, that a leftover `RT-Pass-Probe.addon64` beside the DLL is skipped, and the D3D12 device callback. Through 1.1.0 the add-on was a separate `RT-Pass-Probe.addon64` and the test checked its automatic discovery instead. This is a loading test; it does not validate DXR correctness, in-game visuals, or the ME3 Manager GUI.

## Linux / Proton measurements (1.1.0 development)

Platform: RTX 5090 (driver 620.73), Ryzen 7 9800X3D, Arch Linux, GE-Proton11-14 (vkd3d-proton cae8353e), `VKD3D_CONFIG=no_descriptor_heap`, 3840×2160, RT Maximum, offline ME3 session. Each launch restored the same save; the character stood still at a fixed outdoor view. FPS is the add-on's frame counter over 20-second segments. Settings that can change at runtime were alternated within one session; launch-time settings were alternated across launches (ABAB). Launch-to-launch noise was about ±1 FPS. The scripts are in `tools/bench/`; the [er-bench skill](../.claude/skills/er-bench/SKILL.md) describes the procedure.

| Configuration | FPS (segments) |
| --- | --- |
| Batching off (`BatchMode=0`) | 64.2–67.0 |
| Vegetation batching (1.0.3 behavior) | 91.6–97.2 |
| All-animation batching (`BatchAllAnimation=1`) | 98.4–100.6, higher than vegetation-only in every paired segment |

GPU timestamps at this view: about 250 BLAS refits per frame (235 vegetation, 12 skinned, 2 other animated), 517 vegetation animation dispatches, 2 ray dispatches. Batching reduced vegetation refit time from about 5.7 ms to under 0.5 ms per frame. All-animation batching removed about 0.3 ms more, mainly because skin animation dispatches no longer split vegetation groups.

Rejected experiments, measured the same way:

- Holding post-animation transitions, dropping UAV barriers that only order queued builds, and issuing pre-animation transitions as enhanced barriers with `SyncBefore = VERTEX|PIXEL|RAYTRACING|AS_BUILD` (without compute sync): 96.5 vs 95.2 FPS (within noise). Vegetation animation dispatches went from only 1.10 to 1.02 ms because `SyncBefore = VERTEX|PIXEL|RAYTRACING|AS_BUILD` still drained the GPU command processor ~250 times per frame. (Later revisited with `SyncBefore = NONE, AccessBefore = NO_ACCESS` on objects #2..#N in `AnimOverlap=2`, which eliminated the drains and unlocked +8.6–9.5 FPS — see below.)
- Rewriting refitted BLAS from `PREFER_FAST_BUILD` to `PREFER_FAST_TRACE`: 86.4 vs 95.3 FPS. Rays got 7% faster, but refits cost two to three times more.
- The same rewrite for static BLAS had nothing to change: the game already builds all static BLAS with `PREFER_FAST_TRACE`.

The standalone GPU test (`native_batch_test.exe`, published by CI) passed on the RTX 5090 under GE-Proton11-14 with vkd3d-proton. Arena right-sizing reduced scratch use at this view from 136 MiB to about 4 MiB, without changing FPS. Visual comparison of the character and vegetation with all-animation batching on and off showed no differences beyond normal motion. Long sessions and other areas were not tested.

## Linux / Proton measurements (FPS expansion, official MSVC CI build)

Platform: RTX 5090, Ryzen 7 9800X3D, Arch Linux, GE-Proton11-14 (vkd3d-proton), `VKD3D_CONFIG=no_descriptor_heap`, 3840×2160, RT Maximum, offline ME3 session on the same fixed outdoor view. End-to-end results below are from an ABAB benchmark using the official Windows x64 MSVC CI binary (`EldenRingRT.dll`, 0 `ReShade.log` errors), averaging 20-second steady-state segments after warmup:

| Configuration | Average FPS | Delta vs stock | Delta vs 1.2.0 |
| --- | ---: | ---: | ---: |
| Stock / unbatched (`BatchMode=0`, all opt-outs off) | 66.7 | — | — |
| 1.2.0 baseline (`BatchMode=2`, `BatchAllAnimation=1`) | 100.8 | +34.1 (+51.1%) | — |
| Full defaults (`AnimOverlap=2`, `AsyncBLAS=1`, `BarrierOpt=2`, `CoalesceSubmits=1`, `CompactStaticBLAS=1`) | 112.6 | +45.9 (+68.8%) | +11.8 (+11.7%) |

GPU timestamp breakdown at this view (1.2.0 baseline -> full defaults):

- Animation compute (`CS_anim`, 517 dispatches): `0.980 ms` -> `0.248 ms` (via `AnimOverlap=2` removing ~250 per-object pre-animation barrier drains).
- Deferred BLAS refits on Direct queue (`BLAS_update`): `0.432 ms` -> `0.080 ms` (offloaded to async compute queue via `AsyncBLAS=1`; 268 refits/frame in 1 mega-batch).
- Ray tracing (`DispatchRays`): `2.379 ms` -> `2.248 ms` (static BLAS data compacted in place from `~98.8 MiB` to `~39.6 MiB`, ~60% smaller, with the allocations unchanged, across ~187 static BLASes via `CompactStaticBLAS=1`).
- Barrier optimization & empty-list skipping: ~1,475 barriers elided/frame, ~677 barrier calls merged/frame, ~29 empty command lists skipped/frame.

Isolated feature contributions do not sum linearly to +11.8 FPS because GPU saturation (~99% utilization, ~489 W) and overlapping pass latency compress combined gains (e.g., `AnimOverlap=2` alone yields +8.6–9.5 FPS, `AsyncBLAS=1` adds +2.5–3.1 FPS, `BarrierOpt=2` + empty-list skipping adds +1.7–1.9 FPS, and CPU hot-path cleanup adds +0.8–1.0 FPS).

Visual verification: 4K screenshots captured across stock, 1.2.0, and full-default builds showed mean absolute per-channel pixel differences of `8.87–9.21` (out of 255), below the stock-vs-stock idle-motion floor (`9.60` from wind-animated foliage/particles). Command-stream inspection of Elden Ring's animation command lists confirmed 0 cross-dispatch output buffer reuse within animation batches.

Kept `UNORDERED_ACCESS` round trips (1.3.0): `BarrierOpt` no longer cancels a transition out of `UNORDERED_ACCESS` and straight back, because it orders the dispatches around it. Elden Ring issues about 3 of these per frame at this view (`kept_uav_pairs`), next to about 1,200 barriers that are still elided. CI builds before and after the change, launched in turn on December 23, 2026: 113.4 and 111.2 FPS before, 110.9 and 111.4 FPS after, which is within noise. GPU times per pass were the same, and 12 screenshots showed no artifacts.

Additional rejected experiments during this work:

- `CoalesceSubmits=2` as default: across ~6,400 frames it only coalesced ~0.06 submits/frame (while empty-list skipping alone eliminated ~29 lists/frame), so defaulting to mode `1` preserves the full FPS gain without altering D3D12 queue state-decay boundaries.
- Deferring general `CopyBufferRegion` or non-animation compute barriers: risked subtle ordering hazards without measurable GPU-bound FPS gain.
- Running `CompactStaticBLAS` on refitted dynamic BLASes: disallowed by D3D12 (`ALLOW_COMPACTION` is incompatible with `ALLOW_UPDATE` / dynamic refits).
