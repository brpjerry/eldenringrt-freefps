RT Batching 1.3.0 is faster than 1.2.0 with the same picture: about 111 instead of 101 FPS in the benchmark view (4K, RT Maximum, RTX 5090, Linux/Proton). The game without batching ran at about 67 FPS there. Other scenes and graphics cards will differ. The game limits itself to 60 FPS, and this mod doesn't change that: more than 60 needs a separate FPS unlocker, as in these measurements.

Five new settings in `RTVegetation.ini` bring the gain. All are on by default. To turn one off, close the game and set it to `0`:

- `AnimOverlap=2` lets the animation of many plants and characters run at the same time. This brings most of the gain.
- `AsyncBLAS=1` updates the ray tracing data on a second GPU queue while the game draws.
- `BarrierOpt=2` leaves out waits that order nothing. The ones that make one step wait for the results of another stay.
- `CoalesceSubmits=1` skips empty command lists.
- `CompactStaticBLAS=1` packs the ray tracing data of things that don't move, to about 40% of its size, which makes tracing faster. It stays in its place, so the game doesn't use less graphics memory.

With all five at `0`, the mod works like 1.2.0.

To upgrade, extract the ZIP into a fresh folder and replace the previous RT Batching entry. If you keep your folder, replace `EldenRingRT.dll` in it; settings that are missing from an older `RTVegetation.ini` use the defaults above. If ME3 Manager imported an earlier version, re-import the profile.

Experimental release. **Native Windows was not tested**: all measurements and game runs were made on Linux with Proton. If you see flicker or the game crashes, set the five settings to `0` and report which one makes the difference. Long sessions, all areas and other graphics cards were not tested either.
