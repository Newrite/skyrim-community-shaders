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
