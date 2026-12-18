# Offline static batches

Experimental visual batching for Skyrim SE 1.5.97. A command-line compiler
reads resolved records and loose source meshes while the game is closed.
It writes a fresh MO2 mod with one collision-free NIF per group and a
versioned manifest. The CS fork owns visibility and attachment in game.
The compiler does not need Faster Objects or its cache.

## Build a mod

Use Python 3.10+ and NumPy. Run from the repository root in PowerShell.

~~~powershell
python -B tools/offline_batches/test_mesh.py
python -B tools/offline_batches/bake.py --snapshot farm-input.json --extra save-walls-input.json --mods 'F:\MO2 - Skyrim - VanillaLike\mods' --out .\MyBatches --diagnostics
~~~

The input files are local exports from the resolved load order. Supply one
full snapshot and optionally additional placements with the same epoch.
The compiler refuses to replace an existing directory. Install the contents
of the output as a separate MO2 mod alongside a build of this CS fork.
Disable Faster Objects in the test profile. Keep the original mods active.
Removing the output mod and restarting restores ordinary rendering.

## Input format

The root JSON object has an epoch string, a refs array, a bases dictionary
keyed by FormKey, and a models dictionary keyed by mesh path. Extra snapshots
only need epoch and refs. These rows illustrate the positional schema used
by the local houseCARL export. Each group needs two or more eligible rows.

~~~json
{
  "epoch": "same-resolved-load-order",
  "refs": [
    ["00009659", "060211:Skyrim.esm", "Skyrim.esm", "06EAB9:Skyrim.esm", "18994.148,-16459.418,-4575.948", "0,0,5.268612", "(absent)", 0, "(absent)", "(absent)", "[list: 0 item(s)]", "False"]
  ],
  "bases": {
    "06EAB9:Skyrim.esm": ["WRFenceBaseEnd01", "Static", "Skyrim.esm", "Architecture\\WhiteRun\\WRFarmFence\\WRFenceBaseEnd01.nif", "(absent)", 0, "(not on Static)", "False"]
  },
  "models": {
    "Architecture\\WhiteRun\\WRFarmFence\\WRFenceBaseEnd01.nif": ["PGOutput", 1, ["textures\\pbr\\mx\\farmwall01_c.dds"]]
  }
}
~~~

- Placement fields are cell in hex, FormKey, winning plugin, base FormKey,
  XYZ, rotation in radians, scale, flags, enable parent, VM data, linked
  references and deletion status. Positions and angles are CSV strings.
- Static fields are editor ID, type, winner, model, alternate textures,
  flags, VM data and deletion status.
- Model fields are the winning loose provider directory, shape count and
  texture hints. The compiler compares the actual shader and texture blocks.
- The snapshot is an explicit input. Re-export it after load-order or asset
  changes. This tool does not parse plugins, BSAs or MO2 profiles.

## Grouping and runtime

Only Skyrim.esm forms in the WRFenceBase family with supported PGOutput
stream-100 geometry and yaw-only placements are eligible. No scripted,
linked, flagged or enable-parent placements are batched. Unsupported mesh
layouts abort generation. Each output holds one opaque BSTriShape, one
shader property and one texture set. UVs, colors and index order survive
the transform. The compiler rotates normals, tangents and split bitangents.

The grouping heuristic samples 144 horizontal views per cell. A merge earns
a draw when both members appear together and pays for triangles submitted
when only one appears. Adjust --price (default 16000 triangle equivalents)
and --distance (maximum horizontal separation of origins, default 1200).
The score uses visibility unions. Real bounds, occlusion, shadows, light
selection and fading can change the result. A larger bound can cost GPU time.
Each group stays within one cell, material and vertex format, capped at 32
members and 65535 vertices and triangles. Singletons keep their own shapes.
The output root is an ordinary NiNode. On the Whiterun test scene an
independently loaded BSFadeNode stopped submitting groups beyond 10000
units while the original references still rendered. The current version
uses the cell lifetime and group bound. Individual fade distances can
still differ from the original scene.

CS reads Data\SKSE\Plugins\CommunityShaders\OfflineBatches.json at data load.
Missing manifest, Faster Objects, stale loose files or an unsupported runtime
leave the original scene in use. FNV-1a checks detect changed files. Only
load trusted local NIFs and manifests. CS checks attached cells, forms,
models, geometry, material and world transforms before hiding the source
leaves. The original references, scene roots and Havok bodies stay in place.
One replacement is loaded per update. A detach, invalid member, load or
manual disable releases the replacement and restores the original leaves.
A rejected output stays off for the rest of the process.

With the DevBench bridge enabled, use communityshaders.batches with action
status, enable or disable. The toggle is temporary. Poll until settled is
true and check enabled, active, sources and failures. With --diagnostics,
subtract two status samples and divide by the frames delta. originalPasses
and batchPasses count BSLightingShader SetupGeometry calls for WRFenceBase
and csb_ names, including ungrouped originals. The triangle fields sum the
shape sizes for those calls. These counters do not measure API draw calls
or rasterized pixels. The updateNs delta divided by the frames delta
estimates wall-clock nanoseconds per Present spent inside the scene update,
excluding time waiting for the task to run. Omit --diagnostics for normal use.

## Unified Water batches

The water compiler runs independently of the fence experiment. It can
run alongside Faster Objects. It targets Skyrim SE 1.5.97, the CS Unified
Water implementation in this fork, and the Tamriel worldspace only. Use
the resolved cache from the same mod list and the matching water mesh.
Let CS generate the cache once, then close the game before compiling.
Use Python 3.10+ and NumPy from the repository root.

~~~powershell
python -B -m unittest discover -s tools/offline_batches
python -B tools/offline_batches/water.py --cache "C:\Resolved\SKSE\Plugins\CommunityShaders\UnifiedWaterCache\Tamriel_cache.wc" --watermesh "C:\Resolved\meshes\water\watermesh.nif" --width 8 --out "C:\Build\WaterTiles"
~~~

Replace the example paths with the actual winning files and a new output
directory. Install that directory as a local MO2 mod. Keep the CS assets,
water feature and dependencies enabled. The DLL built from this fork must
win conflicts. There is no ESP or save data. To revert, disable this mod
and the DLL override after quitting Skyrim. Rebuild whenever the water
cache, winning mesh or load order changes. Keep generated assets local.

Only LOD 8, 16 and 32 are candidates. LOD 4 is culled per attached cell.
The compiler groups two or more quads by terrain chunk, water form, exact
height and grid bucket. Widths 4/8/16/32 set the bucket size in cells for
the lower corner of each quad. An individual large quad can extend beyond
that bucket. Each original diagonal, vertex payload and flowmap coordinate
is preserved. A larger bucket reduces calls but can submit more triangles
outside the frustum. The default width is 8.

The loader checks the template and generated mesh fingerprints, then
matches placements to actual cache instructions before retiring the input
rows. A missing file, stale record or failed clone leaves regular UW water
for the affected area. These checks assume trusted local files. The
compact build skips cloning the covered originals. Adding --comparison
keeps both alternatives and exposes temporary enable/disable operations
through communityshaders.watertiles in DevBench.

Use the status action to inspect the number of loaded chunks, groups and
tiles. The planned count covers Tamriel. The visited count includes
repeated attachments. Unmatched records and failed attachments are
cumulative, while mixed counts visibility conflicts on loaded groups.
Loaded groups can be hidden by their parent, including inside interiors.
Check actual D3D11 submissions to confirm rendering.

### Optional D3D11 survey

Create Data/SKSE/Plugins/CommunityShaders/DrawSurvey.enable in an isolated
test mod before launch. The immediate context hooks are installed only
with that file present on SSE 1.5.97. Use communityshaders.survey through
DevBench. For example, request {"action":"capture","frames":90}, then
poll {"action":"status"} until busy is false. Use a single frame with
"detail":true for full draw records. Request {"action":"export","id":1}
with the returned capture ID. Find the JSON in the SKSE log directory.
The calls vector contains Indexed, Draw, IndexedInstanced, Instanced,
IndexedInstancedIndirect, InstancedIndirect, Auto, Dispatch and
DispatchIndirect in that order. Pipeline statistics come from the GPU.

Detailed frames read graphics state and stage indirect grass arguments.
Measure frame time separately. Resource IDs are local to one capture.
Optional geometry tags require matching vertex and index buffers. Tags,
shader categories and binding signatures are diagnostic hints. They
cannot establish equality of per-object constants, lifetime, culling or
material semantics. Remove the marker and restart for normal play.
