ELDEN RING RT BATCHING - PORTABLE PACKAGE
Experimental release; see manifest.json for version and source commit.

QUICK INSTALL

1. Install ME3 for Windows from its official release page:
   https://github.com/garyttierney/me3/releases/latest
   Choose me3_installer.exe. ME3 is a separate requirement, not bundled here.

2. Extract the entire ZIP into a writable folder of your choice, outside the
   game's Game folder. Keep every file inside RT-Batching together. Do not run
   files directly from inside the ZIP. No files need to be copied into Game.

3. Start Steam and close any existing Elden Ring session. Double-click
   "eldenring-rt-batching.me3". The ME3 installer registers this file type.

4. Enable ray tracing in the game's graphics menu. After changing RT, quit
   to the title menu and reload your character to apply it. This mod does
   not change resolution or RT quality automatically.

5. Batching starts enabled with every-frame updates. To confirm loading,
   open the generated probe.log in this folder and look for:
     RT batch experiment loaded; interval=1 native bridge=1 all_animation=1

ME3 MANAGER

Import this ZIP or the included eldenring-rt-batching.me3 profile. It registers
EldenRingRT.dll as an early-loading native mod and lists RTVegetation.ini and
ReShade.ini for the manager to copy beside it. The batching add-on is built
into EldenRingRT.dll; there is no separate add-on file.
If adding the DLL as an external mod manually, keep the whole extracted folder
together and enable early loading for EldenRingRT.dll.

UPGRADING FROM AN ASI PACKAGE

Extract into a fresh folder and replace the previous RT Batching native entry
with EldenRingRT.dll. Keep one RT Batching runtime enabled in the profile.
Versions through 1.0.2 used ReShade64.asi; simply renaming that old binary does
not provide the DLL loading changes in this release.
Versions through 1.1.0 also shipped RT-Pass-Probe.addon64. It is now built into
EldenRingRT.dll; a leftover copy is ignored and can be deleted.

REQUIREMENTS AND SCOPE

Windows x64, DirectX 12, an RT-capable GPU, Elden Ring, Steam, and ME3.
Locally validated with ME3 0.13.0, game 1.17.2 / calibrations 1.17.3, RTX 5090.
Other game versions, GPUs and driver combinations have not been validated.
Use the supplied offline ME3 profile with Easy Anti-Cheat disabled by the
modded launch route. Launch through this profile, not the protected launcher.
No compiler, profiler, FPS unlocker, or separate ReShade installation is needed.
The game retains its normal 60 FPS cap unless you install a separate unlocker.
This package includes no other gameplay mods, shaders, presets, or save files.

SAVES

This profile does not override the save filename. Elden Ring uses its normal
ER0000.sl2 save in the normal save directory.
If upgrading from a profile that used rt-batching.sl2 or another custom save,
progress in that file is not automatically merged into the normal save.
Installation does not move, rename or delete any existing save files.

CONFIGURATION

Batching, full-rate updates, and D3D12 pipeline optimizations are enabled by
default. To change these settings, close the game and edit RTVegetation.ini
before launching:
  [Settings]
  UpdateInterval=1
  BatchMode=2
  BatchAllAnimation=1
  BarrierOpt=2
  CoalesceSubmits=1
  AnimOverlap=2
  CompactStaticBLAS=1
  AsyncBLAS=1
UpdateInterval=1 preserves every-frame updates. Optional UpdateInterval=2
reduces vegetation refits to a two-frame schedule, which can make moving
vegetation's RT representation lag by one frame. BatchMode=2 enables batching;
0 disables it. For original scheduling use BatchMode=0 and UpdateInterval=1.
BatchAllAnimation=1 also batches refits after other animated meshes, such as
characters; 0 limits batching to recognized vegetation as in 1.0.x. The
two-frame schedule always applies to vegetation only.
BarrierOpt=2 elides zero-work redundant resource transitions across separate
barrier calls and defers unused render-target/depth-write entries across
compute, RT, copy, and unrelated UAV barriers, merging adjacent barrier calls
(1 keeps deferred cancellation until the next work command without keeping
RT/DSV transitions across compute/RT/copy; 0 disables).
CoalesceSubmits=1 skips completely empty command lists without merging separate
ExecuteCommandLists calls (2 also coalesces consecutive submissions, opt-in;
0 disables).
AnimOverlap=2 overlaps consecutive animation compute dispatches in a batched
run using D3D12 Enhanced Barriers (SyncBefore=NONE, falling back to normal
barriers if unsupported) and holds post-animation transitions until flush
(1 holds post-animation transitions and elides deferred-BLAS UAV barriers while
keeping legacy pre-animation barriers; 0 disables).
CompactStaticBLAS=1 compacts static PREFER_FAST_TRACE BLASes in-place to reduce
BVH memory and L2 cache footprint without changing geometry or TLAS builds.
AsyncBLAS=1 offloads deferred animation BLAS refits into a single mega-batch on
a dedicated async compute queue, overlapping refits with independent direct-queue
graphics work before RT consumers (0 runs batched refits on the direct queue).

OPTIONAL RESHADE EFFECTS

The included EldenRingRT.dll is a custom ReShade 6.8.0 runtime with the batching
hooks. Keep that filename and binary. A stock ReShade runtime lacks these hooks.
Do not overwrite it or install a second ReShade dxgi.dll alongside this runtime.

Normal ReShade effects are expected to work through the included runtime.
Put effect .fx/.fxh files under reshade-shaders/Shaders and textures under
reshade-shaders/Textures, preserving each shader pack's layout. Press Home
in game to open ReShade, reload effects, and select a compatible preset.
No effects or presets are included. Specific presets have not been tested;
depth-based effects may need depth-buffer configuration and add GPU cost.

HOW IT WORKS AND TRADE-OFFS

The custom D3D12 runtime groups eligible independent acceleration-structure
refits after vegetation and other animation, assigns separate scratch memory,
and submits groups of up to 64. Groups are flushed before dependent work, and
scratch memory is reused only after GPU completion. Resource barriers that
order nothing are merged, held back or left out; BarrierOpt=0 and
CoalesceSubmits=0 turn that off.

Default full-rate mode skips no updates and does not lower ray resolution
or RT quality. Unrecognized or unsupported work keeps its original path.
Scratch memory is sized to the refits (about 4 MiB in a tested scene under
Proton; 1.0.x reserved 8 MiB per command list), with a 512 MiB ceiling. CPU bookkeeping and GPU power use can increase. Gains depend on the
scene; rain alone was not established as the cause of the original slowdown.

Controlled fixed-view testing at Four Belfries, 4K RT Maximum, measured about
28.9 FPS original versus 53.5 FPS batched. Other views reached higher FPS;
these results do not predict every scene. Short movement checks looked normal.
A standalone GPU test of the batching code passed serialization, dependency,
allocation and fence-reuse checks with zero DirectX debug-layer errors. That
debug-layer result applies to the test, not the running game. Long sessions,
all areas, other hooks and every GPU have not been validated.

The package manifest records whether these binaries match the original
game-tested build. Rebuilt binaries require their own validation.
No automatic GPU profiling is active. The built-in diagnostic add-on may create
probe.log, command files and up to eight local animation shader dumps in a
shaders folder. Those generated files are not installation dependencies and
are not included in the ZIP. ReShade also creates local logs and settings. Do not redistribute your used folder wholesale; share the ZIP.

TROUBLESHOOTING AND REMOVAL

- If double-clicking the .me3 file does not open ME3, reinstall ME3 using its
  Windows installer to restore the file association. With me3.exe on PATH,
  you can also open a terminal in this folder and run:
    me3 launch -g eldenring -p ".\eldenring-rt-batching.me3"
- No effect: confirm RT is active after reloading, native bridge=1 in probe.log,
  and BatchMode=2 in RTVegetation.ini. A 60 FPS cap can hide gains above 60.
- Read probe.log and ReShade.log for loading errors. If adding effects, first
  try with those effects disabled. Quit normally before replacing files.
- To uninstall, close the game and delete this extracted folder. Existing
  game saves remain in the normal save directory. Launch your usual profile or
  Steam afterward. No game executables or global settings are replaced here.

PROVENANCE AND NOTICES

ReShade base: v6.8.0, commit 18deaa52de0c425a78b329e9cb3c497281cd00ec.
This is an unofficial modified build, not an official ReShade release.
See LICENSE, THIRD_PARTY.md and licenses/. SHA256SUMS.txt records the
original package files; user-edited settings will naturally change hashes.

ME3 installation and configuration documentation:
https://github.com/garyttierney/me3/blob/main/docs/user-guide/installation.md
https://github.com/garyttierney/me3/blob/main/docs/configuration-reference.md
ReShade shader documentation:
https://github.com/crosire/reshade-shaders
