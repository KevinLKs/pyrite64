# Pyrite64 Fork: Change Notes

Last updated 2027-01-01.

## Overview

This fork makes the Pyrite64 editor stay responsive on projects with thousands of asset files, and it stops one class of crashing ROMs at build time. It changes 17 source files (about 1,200 lines added, 200 removed). The N64 runtime (`n64/engine/`) has one addition, two read-only getters on `AnimModel` (section 7). They change no behavior, so ROM output is the same as upstream for code that does not call them.

If your project has a few dozen assets, you will mostly notice the texture picker and the build error. The speedups matter once a project holds hundreds of models and thousands of images.

| Item | Value |
| --- | --- |
| Upstream base | `ce75156` "preview transforms, honor depth setting in object (#327)", 2026-09-12 |
| Fork commits | `9602da5` "Performance Boost" and `dee4867` "Project Texture Assignment", both 2026-09-24 |
| Platforms | Windows and Linux get the new file watcher. macOS falls back to polling (still faster than upstream). |
| Testing | Built and used on Windows. The test checklist at the end of this file has not been run formally. |

The changes fall into six groups, covered in the sections below: asset watching, lazy loading, a rescan button, a texture picker, a faster build start, and a build check for empty texture slots.

## 1. Asset watching

The editor now learns about changed files from the operating system instead of re-checking every file every 2 seconds. This removes a periodic UI hitch that grows with project size.

**The problem upstream.** `AssetManager::pollWatch()` ran on the UI thread every 2 seconds. Each time, it walked all of `assets/` and `src/user/` and read the modification time of every file. With about 4,600 files that was a visible freeze every 2 seconds. Adding many files at once was also quadratic: each new file searched every existing entry twice (`removeEntryByPath()` and `getByPath()`).

| File | Change | Why |
| --- | --- | --- |
| `src/utils/fileWatcher.h`, `.cpp` (new) | `Utils::FileWatcher`, a recursive directory watcher. Windows: one thread per root using overlapped `ReadDirectoryChangesW`. Linux: one `inotify` thread, adding watches for new subfolders as they appear. The main thread drains results with `takeSettled()`. | The OS reports exactly which paths changed, so the editor does no work while nothing changes. |
| `src/utils/fileWatcher.cpp` | A path is handed out only after it has been quiet for 300 ms. | Large files being copied fire many events. Waiting avoids reading a half-written PNG or `.glb`. |
| `src/utils/fileWatcher.cpp` | If the OS drops events (`ERROR_NOTIFY_ENUM_DIR` on Windows, `IN_Q_OVERFLOW` on Linux), an overflow flag is set. | Some changes are then unknown, so the caller has to do one full rescan to stay correct. |
| `CMakeLists.txt` | Adds the two new files to the `pyrite64` target. | Needed to compile them. |
| `src/project/assetManager.h`, `.cpp` | `pollWatch()` now drains the watcher and passes only the reported paths to a new `applyChanges(upserts, removes)`. On overflow it runs `syncWithDisk()` once. | Work is now proportional to what changed, not to project size. |
| `src/project/assetManager.cpp` | Folder events are expanded: when a folder is moved in, moved out or deleted, its contents are listed and compared against the known files. | Windows and Linux report only the folder itself in those cases, not each file inside it. |
| `src/project/assetManager.cpp` | The watcher starts before the initial scan. | A file that changes during the scan is still caught. It may be refreshed twice, which is harmless. |
| `src/project/assetManager.h`, `.cpp` | New `pathIndex` hash map from a normalized path key to the entry. `getByPath()` is now a single lookup. `applyChanges()` removes all replaced entries in one pass per type, then re-sorts and rebuilds the index once. | Removes the quadratic cost when hundreds of files arrive at once. |
| `src/project/assetManager.cpp` | New `pathKey()` normalizes separators and `.`/`..`. | The OS, the directory scan and stored entries spell paths differently, which would break lookups. |
| `src/project/assetManager.cpp` | Fallback: if there is no backend (macOS) or the watcher fails to start, the old 2 s poll runs. It now uses the modification time from the directory listing instead of opening each file. | Keeps behavior correct everywhere. On Windows the listing already carries the time, so polling is also cheaper than before. |
| `src/project/assetManager.cpp` | Creating a script or node graph adds just that file through `applyChanges()` instead of calling `reload()`. | A full reload rescanned and reset the whole project for one new file. |
| `src/project/assetManager.cpp` | A changed model that was already loaded is reloaded right away, and its thumbnail is invalidated. Images and prefabs are reloaded as before. | Keeps the viewport and asset browser current. |

**What you will notice:** no periodic stutter while idle, and a file dropped into `assets/` appears in the browser within about half a second.

## 2. Lazy model loading and faster project open

Opening a project no longer parses every 3D model or decodes every PNG. Each model is parsed the first time something actually needs it.

**The problem upstream.** On open, the asset manager fully parsed every `.glb` (meshes, materials, animations). It also fully decoded every PNG just to learn its width and height. Open time grew with every model added, even ones no open scene used.

| File | Change | Why |
| --- | --- | --- |
| `src/project/assetManager.h` | `AssetManagerEntry` gains `loaded` and `scaleKnown` flags. | Tracks which models have been parsed and which have a known import scale. |
| `src/project/assetManager.cpp` | The loop that parsed every model at the end of `reload()` is removed. | This was the main open-time cost. |
| `src/project/assetManager.h` | `getEntryByUUID()` calls a new `ensureLoaded()` when it returns an unloaded model. | Every existing caller (scene view, inspector, thumbnails, build) gets a loaded model without code changes. |
| `src/project/assetManager.cpp` | `loaded` is set before parsing starts. | A model that fails to parse is not retried on every access. |
| `src/project/assetManager.h`, `.cpp` | New `getModelScale(uuid)`. It returns the manual scale override if set, otherwise runs the auto-scale calculation on the glTF without parsing meshes or animations. | Some callers need only the scale. Used by the build (section 5). |
| `src/project/project.h`, `.cpp` | `Project` takes a new `editorMode` flag (default `false`) and passes it to the asset manager. | Only the editor starts the file watcher and prepares image previews. Builds create their own `Project` and need neither. |
| `src/editor/globalActions.cpp` | The editor opens projects with `Project(path, true)`. | Turns on editor mode for the editor only. |
| `src/project/assetManager.cpp` | Image previews are prepared only when there is a window and editor mode is on. | The build's copy of the project never draws anything. |
| `src/renderer/texture.cpp` | New `readPngSize()` reads width and height from the PNG header (first 24 bytes: signature plus `IHDR`). It falls back to a full decode for non-PNG files or a malformed header. | A project open no longer decodes every image. Pixels are still read on first GPU use, as before. |

**Trade-off:** the first time you open a scene or select a model that has not been loaded, the editor pauses briefly while it parses. Saved thumbnails on disk do not trigger a load.

## 3. Rescan All Assets button

Project > Settings has a new **Assets** section with a **Rescan All Assets** button. It runs the same full reload as the existing reload hotkey (the `ASSETS_RELOAD` action).

| File | Change | Why |
| --- | --- | --- |
| `src/editor/pages/parts/projectSettings.cpp` | Adds the Assets section, a short note that changes are picked up automatically, and the button. It logs "Full asset rescan done". | With automatic watching, a manual escape hatch is useful when something looks out of date, for example after a network drive or sync tool missed an event. A visible button is easier to find than a hotkey. |
| `src/editor/pages/parts/projectSettings.cpp` | The button is disabled while assets have unsaved changes, with a warning: "Save first, a rescan discards unsaved asset changes". | A full reload rebuilds every entry from disk and would silently throw those edits away. |

## 4. Texture picker

The Texture field in Material Instance and the Model Editor now opens a folder browser with thumbnails, instead of one flat alphabetical list of every image in the project.

**The problem upstream.** With hundreds of images, the flat list was slow to scroll and gave no hint which textures belonged to the model being edited.

| File | Change | Why |
| --- | --- | --- |
| `src/editor/pages/parts/assets/textureEditor.h`, `.cpp` | New `drawTexturePicker(label, texUUID, startDir)`. The field looks like a combo box and opens a popup. | Reusable anywhere a texture is chosen. |
| `textureEditor.cpp` | The popup opens in the folder of the model being edited (the `.glb`'s folder). A home button returns there. An up arrow and clickable breadcrumb segments navigate anywhere under `assets/`. | Most models keep their textures next to them or one level down. |
| `textureEditor.cpp` | "Include subfolders" (on by default) lists every image below the current folder. Subfolders are listed above the images. | A model with a `textures/` subfolder shows its textures right away. |
| `textureEditor.cpp` | Thumbnail grid with names. Hover shows the full path and size. Only visible rows are drawn, using `ImGuiListClipper`, so only those textures get uploaded to the GPU. | Keeps a folder with thousands of images fast. |
| `textureEditor.cpp` | A search box filters by file name in the current folder and below. | Quick lookup by name. |
| `textureEditor.cpp` | Dragging an image from the asset browser onto the field still works. Every change goes through undo/redo. | Keeps upstream behavior. |
| `textureEditor.h`, `.cpp` | `TextureEditor::draw()` takes an optional `modelUUID` (default 0, which opens in `assets/`). | Tells the picker where to start. Existing callers compile unchanged. |
| `src/editor/pages/parts/assets/matInstanceEditor.cpp` | Passes the model's UUID to `TextureEditor::draw()`. | Material Instance slots open in the model's folder. |
| `src/editor/pages/parts/assets/modelEditor.cpp` | Passes the asset's UUID to `TextureEditor::draw()`. | Same for the Model Editor. |

## 5. Faster build start

A build with nothing changed now starts logging immediately and parses only models whose `.t3dm` output is out of date. Upstream spent up to a minute silently parsing every model before the first log line.

**The problem upstream.** A build creates its own `Project` on a worker thread. That copy parsed every model during load, and `buildT3DMAssets()` assumed every model was already loaded. The asset table also read each model's scale from the parsed model.

| File | Change | Why |
| --- | --- | --- |
| `src/build/t3dmBuilder.cpp` | `buildT3DMAssets()` checks `assetBuildNeeded()` first, then loads only that model with `getEntryByUUID()`. Up-to-date models are never parsed. | This is what removes the silent wait. |
| `src/build/t3dmBuilder.cpp` | If a model cannot be found when its turn comes, the build stops with "Model asset vanished during build: path". | Avoids a null dereference if a file is deleted mid-build. |
| `src/build/t3dmBuilder.cpp` | Logs "Converting model N/total: name" per conversion and a summary "3D models: X converted, Y up to date". | Upstream gave no feedback during this step. |
| `src/build/projectBuilder.cpp` | `SceneCtx::addAsset()` gets each model's vertex scale from `getModelScale()` instead of the parsed model. | The asset table needs the scale for every model, including ones that were not converted. This reads only glTF header data, using the same rule as a full load (manual override, else auto scale). |
| `src/build/projectBuilder.cpp` | Logs "Build started, loading project..." right away, then "Project loaded (N ms)". | Shows the build is alive and how long the load took. |
| `src/project/assetManager.cpp` | Builds open the project without editor mode (section 2): no file watcher threads, no image previews. | A build copy draws nothing and must not leave watcher threads running. |

The material writer, placeholder limit, compression, collision building and `.sdata` handling in `t3dmBuilder.cpp` are unchanged from upstream.

## 6. Empty texture slots stop the build

A Material Instance slot set to "Texture" with no texture picked now fails the build with a clear message. Upstream built a ROM that crashed on scene load.

**The problem upstream.** Such a slot was written to the scene file as an invalid asset index. At runtime this was a null sprite, and the ROM crashed with a `NULL pointer dereference` in `Placeholder::update` / `rdpq_sprite_upload` as soon as the scene loaded. Nothing in the editor pointed at the cause.

| File | Change | Why |
| --- | --- | --- |
| `src/project/component/shared/materialInstance.cpp` | Before writing texture slots, `MaterialInstance::build()` checks every set slot in Texture mode. If its texture is missing from the build's asset table, it throws with the slot number, the object name, and the scene name (or "(Prefab)"). It distinguishes "has no texture set" from "uses a texture that no longer exists". | Turns a runtime crash into a build error that names exactly what to fix. The second case also catches a texture deleted after it was assigned. |
| `src/editor/pages/parts/assets/matInstanceEditor.cpp` | Shows a red line under any Texture-mode slot with no valid texture: "No texture set, the build will stop here". | You see the problem in the inspector before you build. |

**Behavior change to be aware of:** a project that built without errors on upstream, but had an empty Texture slot somewhere, will now fail to build until you pick a texture or switch the slot's mode. That ROM would have crashed when it loaded the affected scene, so this only surfaces an existing bug.

## 7. Runtime: AnimModel getters (2026-10-21)

| File | Change | Why |
| --- | --- | --- |
| `n64/engine/include/scene/components/animModel.h` | Two public inline getters: `getSkeleton()` returns the main skeleton (`skelMain`, the one that is drawn), or null before the model is set up. `getVertexScale()` returns the model's vertex scale. | Poke64 draws Stadium's creature flames at a joint of the animated model (`src/user/StadiumFlames.cpp`). It needs the joint's model-space matrix, which lives in the private skeleton, and the vertex scale to convert it to metres the way `AnimModel::draw` does. |

Pyrite copies `n64/engine/` into a project's `engine/` folder on every build, so this file is where the change has to live. On an upstream merge, re-apply it if `animModel.h` changed upstream; nothing else depends on it.

## 8. Runtime: AnimModel clip count (2026-10-26)

| File | Change | Why |
| --- | --- | --- |
| `n64/engine/include/scene/components/animModel.h` | Public inline getter `getAnimCount()`: number of clips in the model, 0 before setup. | Poke64's player controller looks up its idle, walk and run clips by name, which needs the clip count to loop over `getAnim(i)` safely. |

Same rule as section 7: re-apply on an upstream merge if `animModel.h` changed upstream.

## 9. Model picker (2026-11-02)

The Model field in the Model, Animated Model and Collision Mesh components now opens the same folder browser as the texture picker (section 4), with turntable thumbnails, instead of one flat list of every `.glb`.

| File | Change | Why |
| --- | --- | --- |
| `src/editor/pages/parts/assets/assetPicker.h`, `.cpp` (new) | The picker from section 4 moved here as `AssetPicker::draw(label, uuid, fileType, startDir)`. It draws image previews for textures and `ThumbnailCache` turntables for models (hover to spin, cube icon while one is still rendering). | One picker for both asset types. |
| `assetPicker.cpp` | Opens in `startDir` if given, else the selected asset's folder, else the folder last picked from for that asset type, else `assets/`. Textures and models each remember their own last folder. | Lands near the model you are likely to want. |
| `src/editor/pages/parts/assets/textureEditor.cpp` | `drawTexturePicker()` now just calls `AssetPicker::draw()`. | Texture behavior is unchanged. |
| `src/project/component/types/compModel.cpp`, `compAnimModel.cpp` | Use the picker instead of `addAssetVecComboBox`. | Drag-and-drop from the asset browser and undo still work. |
| `src/project/component/types/compCollMesh.cpp` | Uses the picker instead of a plain `ImGui::Combo`, writes through the prop override, and gets the model with `getEntryByUUID()`. | Collision Mesh gains drag-and-drop and undo, respects prefab overrides, and loads a deferred model before reading its meshes. |
| `CMakeLists.txt` | Adds the two new files. | Needed to compile them. |

## 10. MCP bridge: clean shutdown (2026-11-02)

| File | Change | Why |
| --- | --- | --- |
| `src/editor/mcpBridge.cpp` | `stop()` now closes the connected client's socket instead of only calling `shutdown()` on it. Whichever side takes the handle out of `clientSock` closes it. | On Windows `shutdown()` does not wake a blocked `recv()`, so closing the editor with an MCP client connected hung in `join()` until Windows killed it ("Application Hang"). |
| `src/editor/mcpBridge.cpp` | A request arriving during shutdown is refused right away, checked under the job lock. | Such a job could miss the shutdown cleanup and hold up closing for the full 30 s timeout. |

## 11. MCP bridge: exact 64-bit IDs (2026-11-03)

| File | Change | Why |
| --- | --- | --- |
| `src/editor/script/impl/sceneApi.cpp` | Data handed to editor scripts turns any integer outside JavaScript's exact range (more than 2^53) into a decimal string. Data coming back from a script turns a 16 to 20 digit decimal string that is too big for an exact double back into a `uint64`. Covers `fromJson()` (everything returned to JS), `readJsonArg()` (every patch: `setComponent`, `setConfig`, `setProps`...) and `scene.addJSON()`. | JS numbers are doubles. Texture, script, model and component UUIDs went through them rounded, so `texUUID` 14956386055176316953 came back as 14956386055176317000 and an assistant could not pick a texture or script for a slot. |

Scripts now read these IDs as strings (for example `"14956386055176316953"`) and can pass them back as strings or numbers that are already exact. Smaller values, including object UUIDs (32-bit), are unchanged.

## 12. Script fields: named dropdown (2026-12-03)

`[[P64::Enum("0=Route 1, 1=Route 2")]]` on an integer script field shows a dropdown of the names in the inspector and stores the chosen value. Same `value=name` list syntax as `P64::Bitmask`. A stored value with no name shows as "N (unknown)". Combine with a name: `[[P64::Name("1 Area"), P64::Enum("...")]]`. Editor only; the ROM still gets the plain number.

| File | Change |
| --- | --- |
| `src/utils/codeParser.h`, `.cpp` | New `Field::enumValues`, parsed from `P64::Enum` for integer fields. |
| `src/project/component/types/compCode.cpp` | Draws the dropdown for fields with `enumValues`. |
| `data/scripts/defaultObject.cpp`, `defaultObjectData.h` | Template comment documents the attribute. |

## 13. Culled models get their BVH automatically (2026-12-08)

A Model component with Culling on needs the model's BVH: the runtime asserts on it. A newly imported `.glb` starts with "Create BVH" off. Re-exporting a world under a new filename creates a new asset, so the BVH had to be switched back on by hand every time; forgetting it meant a broken ROM.

The scene build now does it. When a culled Model component points at a model with "Create BVH" off, the build:
- turns the setting on and saves the asset's `.conf`
- deletes the old `.t3dm`
- logs a warning that names the model and the object

Scenes are built before models, so the same build converts the model with a BVH.

| File | Change |
| --- | --- |
| `src/project/component/types/compModel.cpp` | `build()`: enables `gltfBVH`, saves the conf, removes the stale output, refreshes the asset's dirty state. Includes `utils/fs.h`. |

## 14. scene.addJSON no longer crashes the editor on bad JSON (2026-12-09)

`src/editor/script/impl/sceneApi.cpp`, `sceneAddJSON`: the object is now deserialized inside a try/catch. A malformed object (for example a component missing its `uuid` or fields) throws while loading. Before, that exception ended the whole editor (`0xc0000409` in ucrtbase), losing unsaved work. Now the script gets `addJSON: invalid object JSON (...)` and the editor keeps running.

## 15. Editor preview no longer stripes textures past +-1024 texels (2026-12-09)

`src/renderer/n64Mesh.cpp`, `N64Mesh::fromT3DM`: t3dm UVs are S10.5 int16 and wrap past +-1024 texels. On hardware the RSP builds texture slopes from 16-bit differences, so a triangle whose corners straddle the wrap still samples correctly. The preview shader interpolated the raw values instead, squeezing ~2000 texels into that one triangle: fine stripes on world-planar UV maps more than ~64 m from the origin (seen on the Viridian Forest trail). Each triangle's corners are now unwrapped relative to its first corner, as the RSP does, and moved back into int16 range by whole 512-texel steps, which is a multiple of every N64 texture repeat, mirrored ones included. Triangles that never cross the wrap are untouched. Preview only: the converter and the ROM are unchanged.

## 16. Model textures are found by folder before a full scan (2026-12-13)

`vendored/tiny3d/tools/gltf_importer/src/parser/materialParser.cpp`, `findTexture()`: when a model's texture was not next to its `.glb`, the importer walked all of `assets/` looking for a PNG with the same filename. It rebuilt that list for every missing texture, so a model using 30 shared textures walked the project 30 times (thousands of files each time), on project open and on every build. The first match won, so two PNGs with the same name picked one silently.

The lookup order is now:

1. Next to the model, with the name Blender wrote and then without a `.001` suffix. A name with no `.png` (a Blender image renamed to `vgym_stone.ci4`) is also tried with `.png` added; the old lookup never found those, so the material had no texture.
2. For each folder from the model's folder up to `assets/`: `<folder>/textures/` and `<folder>/shared/textures/`. The closest folder wins, so an area can override a shared texture of the same name. For `assets/world/overworld/01_pallet_viridian/x.glb` this checks `01_pallet_viridian/textures/`, then `overworld/textures/` and `overworld/shared/textures/`, then `world/textures/` and `world/shared/textures/`, then `assets/textures/` and `assets/shared/textures/`.
3. Anywhere under `assets/`, from one cached scan shared by all models. The scan is redone when a lookup misses and the cache is more than 3 seconds old, so textures added while the editor is open are still found. A match found this way prints a warning naming the model folder and the path used, and lists every candidate if the filename is not unique.

Name matching is now case-insensitive (it was case-sensitive in the old scan). Paths found by steps 2 and 3 use forward slashes, like the old scan; the asset manager normalizes paths, so texture UUIDs still resolve. Converter output is unchanged when a texture is found: only where it is looked for changed.

## 17. Adding an asset no longer rebuilds every model (2026-12-13)

Before: any change to the asset list (an asset added, removed, moved or excluded) deleted every built `.t3dm`, so a single new texture reconverted every model in the project (about 10 minutes for Poke64).

Why that was there: a built model stores its material textures as asset-table indices (`MaterialTex::build`), and adding an asset can shift those indices. This is the only place a `.t3dm` depends on the asset list.

Now:
- While a model is converted, every texture index lookup it makes is recorded (`SceneCtx::assetIdxLog`). After a successful conversion it is saved to `<project>/.p64cache/model_deps/<outPath>.deps`. That folder sits outside `filesystem/`, which is packed into the ROM, and outside `build/`, which is wiped on a list change.
- When the asset list changes, `Build::invalidateModelsForAssetList` checks each built model and deletes it only if:
  - it has no `.deps` file (built before this change, or a conversion that failed),
  - the file is malformed, or
  - any recorded index is different now.

  Kept models are byte-identical to what a rebuild would produce, so the check is exact, not a heuristic.
- Built `.t3dm` files that no longer belong to any model asset are deleted, as the old blanket delete did, so they aren't packed into the ROM.
- Unchanged: `.pf` prefabs, scene data and the code build are still cleaned on a list change, since they are cheap and also store indices.
- The first list change after updating still rebuilds every model once, because no `.deps` files exist yet.

Files: `src/build/sceneContext.h`, `src/project/assets/material.cpp`, `src/build/t3dmBuilder.cpp`, `src/build/projectBuilder.{h,cpp}`.

Tested on Poke64, 2026-12-13:
- Adding a texture caused the one-time full rebuild: 217 models, 205 s.
- Removing it again kept 34 models and rebuilt 183. Every rebuilt model came out different from before, so none was rebuilt needlessly.
- The 34 kept models, force-reconverted afterwards, were byte-identical to the kept files.

Limit: images are ordered in the asset table by **file name**, not folder. A new texture therefore shifts every image whose name sorts after it, and the saving depends on the new name. One near the end of the alphabet keeps almost every model; `buildtest_tmp` (a "b" name) kept only 34. Stable indices (new assets appended to the end) would remove this limit, but would change the runtime asset table layout.

## 18. Fast64 decal materials get a depth offset (2026-12-17)

**Problem.** Fast64's Decal render modes (Opaque Decal, Transparent Decal and the No-AA versions) were dropped
on import: `Project::Assets::Material::fromT3D` copies no z-mode, and Pyrite has no decal z-mode at all. An
overlay meant to sit on the ground either z-fought or had to be lifted a few cm, and the player's feet then sank
into it (Poke64 transition test, seen in ares).

**Change.** `src/project/assets/material.cpp`, `fromT3D`: a material whose imported render mode has
`SOM_ZMODE_DECAL` gets Pyrite's existing Z-Offset (`depthOffsetSet`, `depthOffset = -0x40`, tiny3d's example
value, `FAST64_DECAL_DEPTH_OFFSET`). The engine already applies it through `t3d_state_set_depth_offset`, so the
N64 runtime is unchanged. tiny3d documents the depth offset as "an alternative to decals"; libdragon says
ZMODE_DECAL "will never be bulletproof".

**Effect on existing models.** Only materials with a Decal mode and no saved material override change. In
Poke64 (2026-12-17 scan of 218 models): `water_foam` in `Area1_Pallet_Viridian.glb` and `tt_dirt_decal_xlu` in
the transition test. Materials with a saved override keep it. Tune per material in the model editor (Z-Offset).

**Not done (proposed, Kev to decide).** Importing Fast64's Transparent blend mode (`matT3D.blendMode` is also
dropped; blending comes only from draw layers or the per-material Blending toggle), and the Depth override bug
in `t3dmBuilder.cpp` (writes only the z-write bit, bit 24, for every non-None choice; z-read, bit 23, is never set;
upstream has the same code).

## 19. Material Depth override now sets depth read (2026-12-17)

**Problem.** The model editor's per-material **Depth** override (None / Read / Write / Read+Write) stores two
bits: bit 0 = read, bit 1 = write. The editor viewport decodes them that way, and the engine reads depth read
from flag bit 23 and depth write from bit 24 (`Material::getZRead` / `getZWrite`). But `t3dmBuilder.cpp` wrote
only `(zmode ? 1 : 0) << 24`, so in the ROM **Read** became write-only and **Read+Write** lost its depth test:
the material looked right in the editor and drew through geometry in front of it on the N64.

**Change.** `src/build/t3dmBuilder.cpp`: bit 0 of the setting goes to flag bit 23 (read), bit 1 to bit 24
(write). Bit 23 was unused (AA 19-20, filter 21-22, persp 25, dither 26-29). Engine unchanged.

**Effect on existing models.** Only materials with the Depth override switched on. Poke64 (2026-12-17 scan of
218 models): none have material overrides saved, so nothing changes until someone sets one.

Upstream has the same code; reported as HailToDodongo/pyrite64#364 (bug report only, no upstream PR).

## 20. Editor usability, Model Editor 3D preview & SummerCart64 deploy (2026-12-17)

Ported from `DrawCalls/pyrite64` (PR #1, #3, #4; BSP brush blockout PR #2 intentionally skipped). Editor-only: no N64 engine or scene/project format changes.

- **Model Editor 3D preview & material isolation (`src/editor/modelPreview.{h,cpp}`, `src/editor/pages/parts/assets/modelEditor.{h,cpp}`, `src/renderer/n64Mesh.{h,cpp}`):** Collapsible orbit/pan/zoom preview above the material list with wireframe toggle, reset button, drag-resize handle, and material isolation (picking a material or hovering a material header draws only that material solid and the rest wireframe).
- **Viewport stats overlay & wireframe mode (`src/editor/pages/parts/viewport3D.{h,cpp}`, `src/renderer/pipeline.{h,cpp}`, `src/renderer/scene.{h,cpp}`, `src/renderer/n64Mesh.cpp`):** Toggleable live HUD showing drawn triangles, unique textures, and draw calls for the viewport, plus a line-fill wireframe overlay.
- **Editable camera speed & prefab previews (`src/editor/pages/parts/viewport3D.cpp`, `src/editor/pages/parts/assetInspector.cpp`, `src/editor/pages/parts/assetsBrowser.cpp`):** Drag/type camera speed field in the viewport toolbar (right-click resets, also drives right+left-mouse fly-forward); turntable preview + object/model/triangle/texture/component counts for prefabs in the Asset Inspector, and visibility-guarded prefab thumbnails in the Assets Browser (preserving lazy loading).
- **SummerCart64 USB upload & SD card copy (`src/editor/actions.h`, `src/editor/globalActions.cpp`, `src/editor/keymap.{h,cpp}`, `src/editor/preferences.{h,cpp}`, `src/editor/pages/parts/preferenceOverlay.cpp`, `src/editor/pages/editorScene.cpp`, `src/main.cpp`, `src/utils/proc.{h,cpp}`):** `Build > Build & Upload to SC64` (`sc64deployer upload`, Shift+F12 / Ctrl+Alt+B) and `Build > Build & Copy to SC64 SD Card` (`sc64deployer sd upload`, declining automatically if the console is powered on), configured under Preferences > SummerCart64.

## 21. Material script commands and Model Editor slot fix (2026-12-17)

Editor-only: no N64 engine or file format changes.

- **Scripts can read and override model materials** (`src/editor/script/impl/sceneApi.cpp`): `assets.materials(uuid, name?)` returns a model's materials as imported, with any override applied. `assets.setMaterial(uuid, name, {...})` changes single values on top of that, e.g. `{cullBack: true}` or `{tex0: {dynType: 1}}` (picks a free slot); `null` removes the override. Unknown keys, wrong types and slots that are out of range or already used are refused.
- **The Model Editor saves its placeholder slots** (`src/editor/pages/parts/assets/modelEditor.cpp`): it stored the override before numbering the slots, so the `.conf` kept 0 for every texture and the next reload lost the numbers. Models saved with duplicates are repaired when opened in the Model Editor; save to keep it.
- **A valid slot number never changes** when another texture is added or removed, because game code addresses textures by it. Unused numbers can therefore be left in between. `materialInstance.cpp` writes an empty entry for an unused slot below a used one (the runtime indexes the list by slot), and the viewport preview (`src/renderer/n64Mesh.cpp`) reads the slot from the texture instead of counting.

## 22. The tiny3d edit is kept as a patch (2026-12-17)

`vendored/tiny3d` is a submodule that points at the original repo, so the texture lookup edit in `materialParser.cpp` (the `findTexture()` change described above) can't be committed here directly. It is saved as `patches/tiny3d.patch`, made against tiny3d `62977c0`. After a fresh clone, and before building, run from the repo root:

```
git submodule update --init --recursive
git -C vendored/tiny3d apply ../../patches/tiny3d.patch
```

After editing tiny3d again, refresh it from Git Bash with `git -C vendored/tiny3d diff --binary > patches/tiny3d.patch`. When the submodule is bumped, re-apply the patch and save it again.

## 23. Mesh filters no longer clash with the editor window during a build (2026-12-18)

Editor-only: no N64 engine or file format changes. The bug is in upstream too (checked against `ce75156` and upstream of 2026-12-15).

- **The clash:** tiny-regex compiles every pattern into one static buffer. Builds run on their own thread while the viewport keeps filtering meshes, so a filter could now and then return wrong meshes or none. `src/utils/regexMatcher.h` now holds a lock while a pattern is in use; `meshFilter.cpp` goes through it. New test: `tests/regexMatcher.cpp`.
- **No silent fallback** (`src/project/component/types/compCollMesh.cpp`): a Collision-Mesh whose filter matches nothing used to be built from the whole model. The build now stops and names the component, object, filter and model. An empty filter still means the whole model.

## 24. Three upstream fixes (2026-12-22)

Cherry-picked from upstream `main`; before the full upstream merge (section 28).

- **Late frames** (`81daceb`, `n64/engine/src/vi/swapChain.cpp`): a frame that misses its deadline is shown on the next screen refresh instead of a full frame interval later.
- **Particle buffers** (`93edbd8`, `ptxSystem.h`, `ptxSystem.cpp`): 16-bit particle systems now get a buffer of the right size, and removing a particle clears the right entry.
- **Material draw flags** (`56c832e`, `src/build/t3dmBuilder.cpp`): a material whose override sets the color combiner gets its texture, shade and depth flags worked out from that combiner. Conflicted with section 17 only because both add functions in the same place; both are kept.

## 25. 3D audio from upstream (2026-12-22)

Cherry-picked from upstream `main` (`7a10696`). No conflicts with fork changes.

- **Audio (3D)** component (ID 14): plays a sound at its object's position, with volume and left/right panning based on the listener. Mono files only.
- **Audio Listener** component (ID 15): where sounds are heard from. For a third-person camera, set Position to the player and Rotation to Active Camera.
- **From code:** `AudioManager::play3D()` and `Handle::setPosition()`.
- **Looping changed:** every WAV is now loaded as loopable and `AudioManager` decides per playback (`play2D(asset, true)` loops). Don't call `wav64_play()` directly, because that sound would repeat forever.
- **SDK:** needs a libdragon/RDK with `mixer_ch_set_loop`. The RDK version pinned in section 28 has it.

## 26. MCP bridge: offscreen screenshots (2026-12-24)

New MCP tool `pyrite_screenshot`: an assistant can look at the open scene without taking over the screen. It never moves the user's viewport, mouse or window focus, and works while the editor is covered or minimized.

| File | Change | Why |
| --- | --- | --- |
| `src/editor/sceneCapture.h`, `.cpp` (new) | `CaptureRequest` / `CaptureResult`: JSON parsing and PNG encoding. | Keeps the bridge small. |
| `src/editor/mcpBridge.cpp` | New `{"op": "capture"}` request, answered with a base64 PNG. Rendering happens on the main thread, encoding on the client's thread. | Encoding a large PNG would otherwise stall the editor. |
| `src/editor/pages/parts/viewport3D.*` | `Viewport3D::capture()` renders through the normal viewport code into a viewport that is never shown. `iterateObject()`, `updateComponents()` and `applySceneCamera()` were split out of existing code to share it. | The image matches what the 3D viewport shows. |
| `src/renderer/scene.*` | `drawOffscreen()` runs one copy and render pass in its own command buffer. | `draw()` needs a swapchain image, which a minimized window doesn't have. |
| `src/project/component/types/compAnimModel.cpp`, `src/renderer/skeleton.*` | `AnimModel::getPosedAABB()`, bounds with the bones applied. | `getAABB()` uses vertices relative to their bone, so framing an NPC showed only its legs. `getAABB()` itself is unchanged, collider sizing uses it. |
| `src/renderer/camera.*` | The far plane is now a member (`farPlane`, still 200 m by default). | Framing something large needs a longer view distance. |

Views: the user's viewport, a scene camera, a free look-at, framed objects, and an orthographic top-down map. Objects can be left out (`exclude`), and whole-scene views skip objects with "sky" in their name by default. It shows the editor's preview, not the running game.

## 27. One launcher card per project (2026-12-25)

A project opened as `E:/a/project.p64proj` and as `E:\a\project.p64proj` showed up twice in the launcher, because recent projects were compared as plain text.

| File | Change | Why |
| --- | --- | --- |
| `src/editor/preferences.cpp` | Paths in the recent list are stored in one spelling and compared that way (on Windows also ignoring upper/lower case). Doubles in a saved list are dropped on load; the most recent one stays. | One card per project, and existing doubles go away by themselves. |
| `src/editor/preferences.cpp` | `removeRecentProject()` compares against a copy of the path. | The launcher passes a path that lives inside the list being changed. |

## 28. Upstream merge: RDK, tiny3d and draw layers (2026-12-25)

Merged upstream `main` up to `26448bc`. libdragon is archived and upstream moved to its successor, RDK (realitydevkit).

| Part | Version |
| --- | --- |
| RDK (`vendored/libdragon`, installed SDK) | `39d0d6096130836a65710da6730290701d060272` |
| tiny3d (`vendored/tiny3d`, installed SDK) | `2f509c470d7c031cd0f433fbe76806372432acf8` plus `patches/tiny3d.patch` |
| Compiler | GCC 16.2.0, from the RDK toolchain release |

New from upstream: the viewport draws layer by layer like the console, fixed-Z materials are previewed, an interlacing setting per scene (`viInterlaced`, off by default), 2D drawing is clipped to the current camera, node graphs can be reset, editor scripts can read components (`obj.components`, `obj.getComponent()`), and Noto fonts.

How the overlaps with fork changes were settled:

- **Placeholder slots** (section 21): upstream fixed the same bug. The fork's version stays because it also repairs slots that were saved wrong. The same goes for the fallback to the next free slot in `materialInstance.cpp`.
- **Depth flags** (section 19): both fixes write the same bits; upstream's line is used.
- **Decals** (section 18): unchanged. The depth offset is separate from upstream's fixed-Z change.
- **Viewport stats, wireframe and screenshots** (sections 20 and 26): now wrap upstream's per-layer drawing.
- **3D audio and the three fixes** (sections 24 and 25): already here, not duplicated.

Fork-only change: `data/scripts/mingw_create_env.sh` (the editor's toolchain button) installs exactly the versions above and applies the tiny3d patch. Upstream's script takes the latest of both, without the patch. Update the two commits at the top of the script whenever the submodules move.

After pulling this on an existing clone, take the old patch off first, because it blocks the submodule update:

```
git -C vendored/tiny3d checkout -- tools/gltf_importer/src/parser/materialParser.cpp
git submodule sync
git submodule update --init --recursive
git -C vendored/tiny3d apply ../../patches/tiny3d.patch
```

Then rebuild and reinstall RDK and tiny3d into the SDK, and rebuild the editor.

Unit tests: 34 of 35 pass, as before the merge. "bit-fields are skipped with a warning" fails because the test looks for `[WRN] Bit-fields`, but the logger puts a timestamp between the two. The warning itself is logged. (Test fixed 2026-12-27: it now checks the level and the message separately, 35 of 35 pass.)

## 29. Mirrored and repeated textures that clamp (2026-12-27)

`src/project/assets/material.cpp`, `Material::fromT3D()`: a Fast64 texture axis with Clamp on always got 1 repeat, whatever its low/high said. A 32 px image with Mirror, Clamp and high 63 (the image plus its mirrored copy) lost the mirrored half, and the last pixel column was smeared over that part of the model. Seen on one side of Squirtle's shell in Poke64.

The repeat is now `(high - low + 1) / image size`, never below 1. It stays 1 for images that are not a power of two on that axis, which the RDP cannot repeat. Axes without Clamp still repeat forever. The model editor and viewport use the same value.

Only materials without an override in the model's `.conf` change. In Poke64 that was 44 models (43 Pokemon and one map), checked byte by byte: only repeat values moved, and eight were compared in ares. Built `.t3dm` files are reused, so move the affected ones out of the project's `filesystem/` before building.

## 30. tiny3d update (2027-01-01)

Merged upstream `main` up to `2ddf001`, which only moves tiny3d from `2f509c4` to `62977c0ee9a93e98987c98c53e6fa3827d8d5511`. RDK stays at the version in section 28. `patches/tiny3d.patch` applied unchanged and was saved again; the pinned commit in `data/scripts/mingw_create_env.sh` moved with it.

New from tiny3d: a fix for light colors overflowing when several lights add up, a cleanup of the RSP triangle code, a fix for Fast64 materials exported from Blender 5, and no more crash on glTF files with empty buffers.

Checked: the editor builds, 35 of 35 unit tests pass, the N64 engine compiles against the new tiny3d, and the old and new `gltf_to_t3d` give byte-identical output for 144 Poke64 models (all world and battle models plus a sample of the rest), so built models do not need converting again. In ares, a Poke64 ROM built with each version looked the same: Pallet, Route 2, Celadon and Mt. Moon (at most 0.3% of pixels changed when standing still) and two battle arenas, with the same frame rate and RSP/RDP times.

After pulling this on an existing clone, follow the submodule steps in section 28, then rebuild and reinstall tiny3d into the SDK and rebuild the editor. The installed SDK must match the submodule, also when switching back to an older branch. The game's `.d` files do not list the tiny3d headers, so after changing tiny3d delete a project's compiled objects (`build/src`, `build/stadium_fx`, `engine/build`) before building its ROM.

## Known limits, compatibility and how to verify

Project files written by this fork are the same format as upstream's, so a project can move between the two editors. The fork does not change the scene or prefab format, file migration, or the N64 engine.

**Known limits**

- **First use of a model:** opening a scene or selecting a model that has not been loaded yet causes a short pause while it parses.
- **Bulk drops:** dropping thousands of files at once still costs one pause when they are processed. That pause scales with the new files only, not the whole project.
- **Linux watch limit:** large trees can hit `fs.inotify.max_user_watches`. The watcher logs this, and the editor falls back to full rescans. Raise the limit with `sysctl` if you see the message.
- **macOS:** there is no native backend yet, so macOS uses the improved 2 s poll.
- **Network drives and sync tools:** some do not deliver change notifications reliably. Use Rescan All Assets if the browser looks stale.
- **Line endings:** the fork commits were saved with Windows (CRLF) line endings, so a plain `git diff` against upstream shows whole files as changed. Use `git diff --ignore-cr-at-eol ce75156` to see the real changes.
- **Headers:** the two new `fileWatcher` files carry the upstream copyright header (MIT), matching the rest of the codebase.

**How to verify on your own project.** None of these have been run as a formal pass yet.

- [ ] Idle editor on a large project: no periodic hitch.
- [ ] Copy one PNG into `assets/`: it appears in the browser within about half a second.
- [ ] Copy a folder in, move a folder in (same drive), delete a folder: the browser updates each time.
- [ ] Edit a texture used by an open model: the viewport updates.
- [ ] Compare project open time with upstream on the same project.
- [ ] Rescan All Assets works, and is disabled while there are unsaved asset changes.
- [ ] Texture picker: opens in the model's folder, picking a texture updates the preview, Ctrl+Z undoes it.
- [ ] Picker up arrow, breadcrumbs, search and drag-and-drop from the asset browser all work.
- [ ] Model picker (Model, Animated Model, Collision Mesh): opens in the model's folder, thumbnails spin on hover, Ctrl+Z undoes a change.
- [ ] Close the editor while an MCP client is connected: it exits right away.
- [ ] MCP: `scene.getComponent` on a Model shows `texUUID` as a string, and setting it back through `setComponent` picks the right texture.
- [ ] Build with nothing changed: logging starts immediately, "Project loaded" takes a few seconds at most, and the summary reads "0 converted".
- [ ] Edit one `.glb` and build: only that model converts.
- [ ] The ROM runs with models at the same scale as an upstream build.
- [ ] A script field with `P64::Enum` shows a dropdown of names; picking one saves its number, Ctrl+Z undoes it.
- [ ] Set a Material Instance slot to Texture with nothing picked: the inspector shows the red warning and the build stops with the object, slot and scene named.
- [ ] Turn "Create BVH" off on a model used by a Model component with Culling on, then build: the log warns, the checkbox is on again, and the ROM runs.
- [ ] `scene.addJSON({name:"bad", components:[{id:0}]})` from an editor script throws a JS error and the editor stays open.
- [x] Open the Viridian Forest scene and look at the trail near the gatehouse (about 64-80 m from the origin): no fine stripes, and it matches the ROM.
- [x] A Fast64 Transparent Decal material (Poke64 `tt_dirt_decal_xlu`) shows Z-Offset -64 in the model editor and draws flush on the ground in ares with no z-fighting.
- [ ] A material with the Depth override set to Read+Write is hidden behind an opaque object in front of it in ares, as in the editor viewport.
- [ ] Model Editor shows an interactive 3D preview above the material list; hovering or picking a material isolates it while the rest draws wireframe.
- [ ] Viewport toolbar toggles show live triangle/texture/draw-call stats and wireframe overlay, and the camera speed drag field adjusts fly speed (right-click resets to 1.00x).
- [ ] Prefabs show a turntable preview and object/tri/texture/component counts in the Asset Inspector, and visible prefabs show their first model's thumbnail in the Assets Browser.
- [ ] Preferences > SummerCart64 configures `sc64deployer` path, upload args, and SD folder; Build menu shows Upload to SC64 and Copy to SC64 SD Card.
- [x] Set two textures of one material and one of another to Tile, save, reload assets: the slots are 0, 1, 2 in the `.conf` and after the reload.
- [ ] A model with an unused slot below a used one scrolls the right texture in ares.
- [x] Build (CLI) with a Collision-Mesh filter that matches nothing: it stops with the component, object and filter named.
