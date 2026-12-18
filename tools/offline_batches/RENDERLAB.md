# RenderLab experiments on Skyrim SE 1.5.97

Build Community Shaders with `DEVBENCH_BRIDGE=ON` and the matching DevBench host. Use a disposable profile with frame generation disabled. The profiling DLL, devbench integration and survey hooks change CPU costs. Keep them loaded for both sides of an experiment.

## Asset inputs

The object LOD library is optional and separate from the near geometry library. Copy only matching generated files into the profile, preserving their paths relative to Data.

* `meshes/csbatches/lodbatches.nif` contains one BSTriShape per group, with world-space vertices and original rendering properties.
* `SKSE/Plugins/CommunityShaders/LodBatches.json` identifies the mesh and source BTO files by byte size and FNV-1a. Use only locally built, trusted assets. Regenerate the library when any source changes.
* `SKSE/Plugins/CommunityShaders/LabCulling.hlsl` is the compute shader in this directory. The GPU survey compiles it on demand.

To compare the adaptive variant, stage `LabCullingRefined.hlsl` under the same runtime filename `LabCulling.hlsl` before launch. The group test stays conservative. For a leaf the coarse level cannot reject, refine only overlapping child tiles. When the 64-sample or 48-tile budget is exhausted the leaf stays visible. Check both false rejections and remaining extra instances relative to the CPU base-depth reference. The standalone indirect geometry test and the live survey have different candidate sets.

The matching local generator is `results/RenderLab/LodBake/Aggressive/aggressive.py` in the SkyLab workspace. Use `--without-lod4 --out results/RenderLab/LodBake/Aggressive/LOD8-16` for the runtime library. Run again with `--verify` to validate it. Its plans depend on local Tamriel BTOs and tagged DrawSurvey captures. Game assets and traces stay outside this repository.

The v2 loader accepts full-range LOD8 and LOD16 groups only. It checks members, shape and parent data, original geometry bounds and segment ranges. LOD4 requires a live per-view segment mask, and the wider offline experiment is deliberately rejected by this loader.

## Short trials

1. Call `communityshaders.lodbatches` with `{"action":"status"}` in a settled exterior. Check availability. A valid library installs visibility hooks at load. Replacement starts disabled.
2. Use `{"action":"set","mode":1}` to check residency and matches. Mode 4 collects complete visible groups for the main camera. Mode 5 also collects each water cubemap view independently. Avoid modes 2 and 3 for quality comparisons. They are early whole-group tests which can add geometry.
3. Require a stable rebuild count, nonzero saves and zero overflow. Check secondary saves in mode 5. Capture both Lighting and Utility draws, including the original index ranges and materials. Compare the same face when checking reflections. A nonzero active group count alone does not demonstrate a submission.
4. Always restore mode 0 and verify it before travel or another series. Restore near batches separately via `communityshaders.batches` with `{"action":"disable"}`.
5. The separate `communityshaders.reflectiontrial` alters update cadence in mode 2. Mode 0 records normal face requests. Use short windows and stop in a finally block. Reduced cadence can leave stale water reflections. The trial expires automatically.
6. Use `communityshaders.gpureplay`, `communityshaders.depthsurvey`, `communityshaders.cascades` and `communityshaders.lightattach` for separate diagnostic captures. The depth replay reads already rendered depth. It cannot establish that the earlier geometry was safe to drop. The in-game compute check does not replace Skyrim's indexed draws.

Keep the camera, weather, cell and focus stable during each timed series. Alternate the modes in ABBA and BAAB order. Compare adjacent window medians and check the upper tail separately. Record screenshots and detailed GPU queries outside timing windows.
