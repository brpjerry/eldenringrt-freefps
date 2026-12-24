# Architecture

## Recognition and dispatch

The add-on recognizes vegetation animation from available pipeline debug names and checks shader-model bytecode. The observed shaders were compute Shader Model 6.0; the eligibility gate allows pre-RayQuery compute models through 6.4. It tags qualifying dispatches for the native runtime. Unknown shaders are conservative boundaries.

The add-on is compiled into `EldenRingRT.dll` and registered by ReShade's add-on manager as a built-in add-on named "RT Pass Probe", alongside ReShade's own Generic Depth and Effect Runtime Sync. It calls the native batching functions directly. A leftover `RT-Pass-Probe.addon64` from a 1.1.0 or older package is skipped with a warning in `ReShade.log`, so its events are not registered twice. The packaged runtime is `EldenRingRT.dll`; its initialization treats that filename as a portable native module, keeping settings and add-on discovery beside the DLL. Stock ReShade and renamed older releases lack this initialization change.

The ME3 profile loads the DLL early. Its `config` companion list tells ME3 Manager to copy the two settings files (`RTVegetation.ini`, `ReShade.ini`) alongside the native DLL when importing the profile; documentation, notices and checksums stay in the ZIP. These entries are manager metadata.

## Eligible refits

Only supported in-place BLAS refits on direct command lists qualify. Geometry descriptors are copied; inputs, transforms, destinations and scratch ranges are checked. Initial builds, unsupported/postbuild work, TLAS construction and nonqualifying geometry use the original path.

Committed resources are marked. Placed resources are checked against their heap allocation and live aliases. Unknown, reserved, shared and overlapping allocations are excluded.

## Scheduling and synchronization

The runtime defers eligible independent refits across safe animation dispatches, using separate 256-byte-aligned scratch regions. Groups are bounded by 64 builds and the current arena's size.

With `BatchAllAnimation=1` (default), any compute pipeline whose debug name contains `_Animation` and whose bytecode is pre-RayQuery counts as safe, not only recognized vegetation. This covers skinned characters (`_Animation_Skin`) and other animated meshes. The argument is the same as for vegetation: such shaders cannot read an acceleration structure, and writing a queued build input requires a state transition that flushes the queue first. Skin dispatches previously also split vegetation groups, since every unrecognized dispatch flushes. When `AnimOverlap=0` and `BarrierOpt=0`, original resource barriers remain and additional UAV barriers bound groups.

Dependency transitions, aliasing, repeated destinations, unknown compute, ray dispatch, draws, copies, queries, indirect work, TLAS builds and command-list completion flush queued work. External game-issued Enhanced Barriers and predication disable batching for that list until reset.

Scratch arenas are retained by command lists and queue submission receipts. Arena sizing (`src/native/er_scratch_policy.hpp`) starts at 256 KiB and grows by powers of two to hold the queued batch, up to 8 MiB. Queued builds keep their offsets in the larger arena, so groups split only beyond 8 MiB or 64 builds, as with 1.0.x. Audit mode simulates the same sizing. A list keeps any arena that a flushed batch used until reset, and reports all of them at submission. When a new arena would exceed the pool cap, idle arenas (no owning list, all fences complete) are freed first. Reuse requires released list ownership and completed fences from every recorded submission. The pool is capped at 512 MiB; failure falls back to original work. Fixed 8 MiB arenas (1.0.x) let idle command lists pin the pool: one long Windows session hit the cap and rejected every later candidate.

## Additional D3D12 optimizations (1.2.x+)

Five opt-out optimizations extend the runtime beyond BLAS refit batching without changing visual output:

- **Animation compute overlap (`AnimOverlap`, default `2`)**: Within an animation command list, the game dispatches each animated mesh's compute shader sequentially with a pre-animation `SRV->UAV` transition, a post-animation `UAV->SRV` transition, and a BLAS `UAV` barrier per mesh. Captured Elden Ring command streams confirm that animated meshes in these lists write distinct output vertex buffers with no cross-dispatch data dependencies.
  - Mode `1` holds post-animation `UAV->SRV` transitions until flush and elides UAV barriers that only ordered deferred BLAS refits.
  - Mode `2` additionally emits pre-animation `SRV->UAV` transitions for objects #2..#N in a group via D3D12 Enhanced Barriers (`SyncBefore = NONE`, `AccessBefore = NO_ACCESS`, `SyncAfter = COMPUTE_SHADING`, `AccessAfter = UNORDERED_ACCESS`) when the device reports `D3D12_FEATURE_D3D12_OPTIONS12::EnhancedBarriersSupported` (falling back to legacy `ResourceBarrier` if unsupported or when a single call exceeds 16 transitions). Object #1 still runs a legacy barrier that drains prior readers, and held post-animation transitions flush before any BLAS build, buffer copy, or non-safe dispatch.
- **Async compute BLAS refits (`AsyncBLAS`, default `1`)**: Instead of executing deferred animation BLAS refits synchronously on the Direct queue at command-list close, the runtime transfers them to a dedicated `D3D12_COMMAND_LIST_TYPE_COMPUTE` queue. Direct signals a `direct_to_async` fence after the last animation list in an `ExecuteCommandLists` submission (once all animation dispatches and held post-animation transitions have completed); the compute queue waits on that fence, builds all deferred refits across the submission in one mega-batch with one trailing UAV barrier, and signals `async_done`. Any consuming Direct (or secondary) queue waits on `async_done` before the next list containing a TLAS build, `DispatchRays`, `CopyRaytracingAccelerationStructure`, `EmitRaytracingAccelerationStructurePostbuildInfo`, `ExecuteIndirect`, unverified compute dispatch, or an untracked (proxy-less) command list. This assumes animation command lists are not re-executed after being closed without reset (true for Elden Ring, which resets command lists every frame).
- **Barrier elision and merging (`BarrierOpt`, default `2`)**: Buffers legacy `ResourceBarrier` calls between draws, dispatches, copies, and barriers to merge adjacent calls into a single driver call (`BarrierOpt=1` and `2`), cancel zero-work `A->B->A` transitions, and collapse `A->B->C` chains. A round trip that starts in `UNORDERED_ACCESS` is never cancelled, because it is what makes the next dispatch wait for the writes of the one before; `kept_uav_pairs` in `batchstatus` counts them. In mode `2`, `SRV->RTV` and `SRV->DSV` entry transitions are also deferred across compute, RT, copy, and UAV work that does not touch the render target/depth buffer, cancelling unused enter/exit pairs emitted by empty or culled passes.
- **Empty command-list skipping & submission coalescing (`CoalesceSubmits`, default `1`)**: Mode `1` omits empty command lists (lists that recorded no GPU commands after barrier elision) from `ExecuteCommandLists` without merging separate game submissions (note that `AsyncBLAS=1` still inserts queue fence boundaries around animation lists and RT consumers). Mode `2` (opt-in) additionally buffers consecutive non-consuming Direct submissions until a `Present`, `Signal`, `Wait`, RT consumer, or ReShade immediate command-list flush.
- **In-place static BLAS compaction (`CompactStaticBLAS`, default `1`, launch-time)**: Intercepts `GetRaytracingAccelerationStructurePrebuildInfo` and `BuildRaytracingAccelerationStructure` for non-updatable `PREFER_FAST_TRACE` static BLASes (when both destination and scratch buffers have headroom for `ALLOW_COMPACTION`), injects `ALLOW_COMPACTION`, and emits `COMPACTED_SIZE` postbuild info. Several frames later, right before a TLAS build on the Direct queue, each candidate is compacted into a retained power-of-two temporary buffer and cloned back in place to its original GPU virtual address. Any subsequent BLAS build targeting the same `dest_va` invalidates pending compaction entries for that address.

## Update cadence

`UpdateInterval=1` preserves every update. The optional interval 2 policy uses a stable address hash to distribute vegetation across frames, while preserving first use, reappearance and repeated same-frame builds. It can leave the RT representation one frame behind moving vegetation.

## Development features

The current add-on retains status/command IPC, short timestamp captures, audits and startup dumps of up to eight observed animation shaders. These are development features; the public package does not include live-control scripts. Timestamp allocations occur only on a capture request.

Do not interpret a profiler label as an intrinsic pass cost when batching moves work across labels. Do not publish locally dumped game shaders, saves, traces or logs containing machine paths.
