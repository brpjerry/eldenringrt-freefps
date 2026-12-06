RT Batching 1.2.0 ships as a single DLL. Batching behavior and defaults are unchanged from 1.1.0.

- The RT Pass Probe add-on is now built into `EldenRingRT.dll`; there is no separate `RT-Pass-Probe.addon64`. A leftover copy from an older install is ignored, with a warning in `ReShade.log`, and can be deleted.
- The `.me3` profile lists only the two settings files (`RTVegetation.ini`, `ReShade.ini`) for ME3 Manager to copy beside the DLL. README, license notices, checksums and the manifest still ship in the ZIP but are no longer copied on import.

To upgrade, extract the ZIP into a fresh folder and replace the previous RT Batching entry, or replace `EldenRingRT.dll` in your existing folder and delete `RT-Pass-Probe.addon64`. If ME3 Manager imported an earlier version, re-import the profile or shorten the entry's `config` list to the two settings files.

Experimental release: compiled and packaged in CI, where the DLL loading test checks the built-in add-on. The native batching code is unchanged from 1.1.0, so the GPU test was not re-run on hardware. An in-game smoke check ran on Linux/Proton with an RTX 5090: the built-in add-on loaded with batching enabled and the session exited cleanly. FPS was not re-measured, and native Windows was not tested.
