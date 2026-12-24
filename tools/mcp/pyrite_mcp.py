"""
Pyrite64 MCP server.

Lets an MCP client (Claude Desktop, Claude Code, ...) inspect and edit the scene that is
open in a running Pyrite64 editor. It talks to the editor's built-in bridge
(src/editor/mcpBridge.cpp) on 127.0.0.1, which runs editor scripts (JavaScript) on the
editor's main thread.

Run:   python pyrite_mcp.py          (stdio transport, what Claude Desktop expects)
Env:   PYRITE_MCP_PORT  bridge port, default 6464 (must match the editor)
"""

from __future__ import annotations

import base64
import json
import math
import os
import socket
import threading
import time
from typing import Any

try:  # mcp >= 2
    from mcp.server.mcpserver import Image, MCPServer as _Server
    from mcp.server.mcpserver.exceptions import ToolError
except ImportError:  # mcp 1.x
    from mcp.server.fastmcp import FastMCP as _Server, Image
    from mcp.server.fastmcp.exceptions import ToolError

HOST = "127.0.0.1"
PORT = int(os.environ.get("PYRITE_MCP_PORT", "6464"))

JS_API = """
Editor script globals (JavaScript, QuickJS):
  scene.list() -> [{id,name,loaded,onBoot,onReset}]   scene.current() -> {id,name,objectCount} | null
  scene.load(id)                          scene.objects(rootUUID?, maxDepth?) -> tree summary
  scene.newScene(name?, open=true)        scene.rename(name) | scene.rename(id, name)
  scene.duplicate(id, name?)              scene.deleteScene(id, force=false)
  scene.config() / scene.setConfig(patch) open scene's settings (fb size, clear color, physics, layers...)
  scene.find(text) -> [SceneObject]       scene.get(uuid) -> SceneObject | null
  scene.create(name, parentUUID?)         scene.addModel(assetUUID) / scene.addPrefab(assetUUID)
  scene.addJSON(objJson, parentUUID?)     scene.serialize(uuid) -> full object JSON incl. components
  scene.remove(uuid)                      scene.move(uuid, targetUUID (0 = root), asChild = true)
  scene.select([uuids])                   scene.setEnabled(uuid, bool)
  scene.addComponent(uuid, idOrName) -> componentUUID   scene.removeComponent(uuid, componentUUID)
  scene.getComponent(uuid, compUUID) -> {uuid,id,type,name,enabled,data}
  scene.setComponent(uuid, compUUID, {name?, enabled?, data?})   data is merge-patched
  scene.setProps(uuid, {name, enabled, selectable, visMask, proportionalScale})
  scene.createPrefab(uuid, subDir?) -> prefabAssetUUID   scene.unpackPrefab(uuid)
  project.config() / project.setConfig(patch)   name, romName, sceneIdOnBoot, sceneIdOnReset, debugMenu,
    collLayer0..7, visLayer0..7, romHeader, metadata, pathEmu, pathN64Inst
  assets.config(uuid) / assets.setConfig(uuid, patch)   import settings (format, baseScaleOverride,
    gltfBVH, compression, exclude, autoRun, wav*, font*, data)
  assets.createScript(name, isGlobal=false, subDir?)    assets.createNodeGraph(name) -> uuid
  assets.list(type?) type: image|audio|font|model|code_object|code_global|prefab|node_graph|music|editor_script
  assets.get(assetUUID) -> {uuid,name,path,type,animations?}
  components.list() -> [{id,name}]
  editor.save() editor.build(run?) editor.isBuilding() editor.reloadAssets() editor.getSelObjects()
  history.markChanged(desc) history.undo() history.redo()
  console.log(text) console.read(maxChars?)
SceneObject: .uuid .name .pos {x,y,z} .rot quaternion {x,y,z,w} .scale {x,y,z} (assignable)
Asset and component UUIDs are strings (64-bit). Object UUIDs are numbers.
setConfig/setComponent patches follow JSON merge-patch: objects merge, arrays are replaced whole,
null deletes a key.
Each call runs in its own block scope; use globalThis.name = ... to keep helpers between calls.
After changing the scene call history.markChanged("what changed") so it can be undone.
The value of the last expression is returned (objects as JSON).
""".strip()

mcp = _Server(
    "pyrite64",
    instructions=(
        "Tools for the Pyrite64 N64 game editor. The editor must be running with a project open. "
        "Prefer the specific tools; use pyrite_run_js for anything they don't cover.\n\n" + JS_API
    ),
)


# ---------------------------------------------------------------- bridge connection

class BridgeError(ToolError):
    """Shown to the model as-is (script errors, editor not running)."""


class Bridge:
    def __init__(self, host: str, port: int):
        self.host, self.port = host, port
        self.sock: socket.socket | None = None
        self.buf = b""
        self.next_id = 1
        self.lock = threading.Lock()

    def _connect(self) -> None:
        try:
            self.sock = socket.create_connection((self.host, self.port), timeout=5)
        except OSError as e:
            self.sock = None
            raise BridgeError(
                f"Can't reach the Pyrite64 editor on {self.host}:{self.port}. "
                "Is the editor running (a build with the MCP bridge)?"
            ) from e
        self.sock.settimeout(60)
        self.buf = b""

    def _roundtrip(self, payload: dict) -> dict:
        self._connect()
        try:
            assert self.sock is not None
            self.sock.sendall((json.dumps(payload) + "\n").encode("utf-8"))
            while b"\n" not in self.buf:
                chunk = self.sock.recv(65536)
                if not chunk:
                    raise ConnectionError("editor closed the connection")
                self.buf += chunk
            line, self.buf = self.buf.split(b"\n", 1)
            return json.loads(line.decode("utf-8"))
        finally:
            # Close after each request so multiple MCP clients (e.g. Claude + Antigravity)
            # can share the same Pyrite64 editor bridge without blocking each other.
            self.close()

    def request(self, payload: dict) -> dict:
        with self.lock:
            payload = dict(payload, id=self.next_id)
            self.next_id += 1
            try:
                return self._roundtrip(payload)
            except (OSError, ConnectionError):
                # editor restarted or another client briefly held the bridge; retry once
                self.close()
                time.sleep(0.1)
                try:
                    return self._roundtrip(payload)
                except (OSError, ConnectionError) as e:
                    self.close()
                    raise BridgeError(f"Lost connection to the editor: {e}") from e

    def close(self) -> None:
        if self.sock is not None:
            try:
                self.sock.close()
            except OSError:
                pass
        self.sock = None


bridge = Bridge(HOST, PORT)


def js(code: str) -> Any:
    """Runs JS in the editor. Returns parsed JSON when possible, raises on script errors.
    The code is wrapped in a block so const/let names don't leak into the editor's global
    scope between calls (the block still yields the last expression's value)."""
    res = bridge.request({"code": "{\n" + code + "\n}"})
    text = res.get("result", "")
    if not res.get("ok"):
        raise BridgeError(text or "script failed")
    try:
        return json.loads(text)
    except (TypeError, ValueError):
        return text


def q(value: Any) -> str:
    """Encodes a Python value as a JS literal."""
    return json.dumps(value)


def euler_to_quat(deg: list[float]) -> dict:
    """XYZ euler angles in degrees -> quaternion {x,y,z,w} (rotation applied X, then Y, then Z)."""
    rx, ry, rz = (math.radians(a) / 2 for a in deg)
    cx, sx = math.cos(rx), math.sin(rx)
    cy, sy = math.cos(ry), math.sin(ry)
    cz, sz = math.cos(rz), math.sin(rz)
    return {
        "x": sx * cy * cz - cx * sy * sz,
        "y": cx * sy * cz + sx * cy * sz,
        "z": cx * cy * sz - sx * sy * cz,
        "w": cx * cy * cz + sx * sy * sz,
    }


def vec(v: list[float] | None) -> dict | None:
    if v is None:
        return None
    if len(v) != 3:
        raise BridgeError("expected [x, y, z]")
    return {"x": v[0], "y": v[1], "z": v[2]}


def transform_js(var: str, pos, rot_euler_deg, rot_quat, scale) -> str:
    parts = []
    if pos is not None:
        parts.append(f"{var}.pos = {q(vec(pos))};")
    if rot_quat is not None:
        if len(rot_quat) != 4:
            raise BridgeError("rot_quat must be [x, y, z, w]")
        parts.append(f"{var}.rot = {q(dict(zip('xyzw', rot_quat)))};")
    elif rot_euler_deg is not None:
        if len(rot_euler_deg) != 3:
            raise BridgeError("rot_euler_deg must be [x, y, z]")
        parts.append(f"{var}.rot = {q(euler_to_quat(rot_euler_deg))};")
    if scale is not None:
        if isinstance(scale, (int, float)):
            scale = [scale, scale, scale]
        parts.append(f"{var}.scale = {q(vec(scale))};")
    return "\n".join(parts)


# JS helper: resolves an asset by uuid, exact name, file name, or project path
FIND_ASSET = """
function __findAsset(key, type) {
  const list = assets.list(type);
  const k = String(key).toLowerCase();
  const hit = list.find(a => a.uuid === String(key))
    || list.find(a => a.name.toLowerCase() === k || a.path.toLowerCase() === k)
    || list.find(a => a.name.toLowerCase().replace(/\\.[^.]+$/, '') === k);
  if (!hit) throw new Error(type + " asset not found: " + key);
  return hit;
}
"""


def obj_result(var: str = "o") -> str:
    return f"({{uuid: {var}.uuid, name: {var}.name, pos: {var}.pos, rot: {var}.rot, scale: {var}.scale}})"


# ---------------------------------------------------------------- tools

@mcp.tool()
def pyrite_status() -> dict:
    """Checks the editor connection and returns the open scene and basic project info."""
    return js("({scene: scene.current(), scenes: scene.list(), building: editor.isBuilding(),"
              " selected: editor.getSelObjects().map(o => o.uuid)})")


def pyrite_run_js(code: str) -> Any:
    return js(code)


pyrite_run_js.__doc__ = (
    "Runs arbitrary editor-script JavaScript in the open editor and returns the value of the "
    "last expression. Use for anything the other tools don't cover (batch edits, procedural "
    "layout, editing component settings). Call history.markChanged(\"...\") after scene changes "
    "so they can be undone.\n\n" + JS_API
)
pyrite_run_js = mcp.tool()(pyrite_run_js)


@mcp.tool()
def pyrite_load_scene(scene_id: int) -> Any:
    """Opens a scene by id (see pyrite_status for the list). Unsaved changes in the current scene
    may be lost, so call pyrite_save first if needed."""
    return js(f"scene.load({int(scene_id)}); scene.current()")


# ---------------------------------------------------------------- screenshots

def _object_uuid(key: int | str) -> int:
    """Object UUID from a UUID or name (exact match first, then a unique partial match)."""
    if isinstance(key, int):
        return key
    if key.isdigit():
        return int(key)
    hits = js(f"scene.find({q(key)}).map(o => ({{uuid: o.uuid, name: o.name}}))") or []
    exact = [h for h in hits if h["name"].lower() == key.lower()]
    hits = exact or hits
    if not hits:
        raise BridgeError(f"No object named '{key}' in the open scene")
    if len(hits) > 1:
        listing = ", ".join(f"{h['name']} ({h['uuid']})" for h in hits[:10])
        raise BridgeError(f"'{key}' matches {len(hits)} objects, pass a uuid: {listing}")
    return hits[0]["uuid"]


@mcp.tool(structured_output=False)
def pyrite_screenshot(
    view: str = "viewport",
    objects: list[int | str] | None = None,
    exclude: list[int | str] | None = None,
    camera: int | str | None = None,
    look_from: list[float] | None = None,
    look_at: list[float] | None = None,
    yaw: float = 35.0,
    pitch: float = -25.0,
    zoom: float = 1.0,
    size_m: float | None = None,
    fov: float | None = None,
    width: int | None = None,
    height: int | None = None,
    fog: bool | None = None,
    overlays: bool = False,
    collision: bool = False,
    wireframe: bool = False,
    save_path: str | None = None,
) -> Any:
    """Renders the open scene offscreen and returns it as an image. Never touches the user's
    viewport, mouse or window focus, and works while the editor is covered or minimized.
    It is the editor's preview, not the running game (no scripts, HUD or VI filtering).

    view:
      "viewport"  what the user is looking at in the 3D viewport
      "camera"    through a scene camera at its own resolution (camera = object name/uuid,
                  default: the first camera in the scene)
      "lookat"    from look_from towards look_at, both [x, y, z] in meters
      "object"    frames objects (names/uuids, empty = whole scene) from yaw/pitch degrees:
                  yaw 0 looks towards -Z, 90 towards -X, negative pitch looks down
      "top"       orthographic top-down map with -Z up and +X right. Fits objects (empty = whole
                  scene), or centers on look_at with size_m meters of visible height
    exclude: objects (names/uuids) to leave out, e.g. a roof. By default whole-scene "object" and
    "top" views leave out objects with "sky" in their name (listed as autoExcluded), since a sky
    dome hides everything below it. Pass [] to keep them.
    zoom > 1 moves closer ("object", "top"). fov is vertical, in degrees.
    width/height: 16-4096 pixels, giving only one keeps the aspect ratio.
    fog: default follows the user's viewport toggle, and is off for "object" and "top".
    overlays adds the grid, icons and selection boxes, collision adds collision meshes and colliders.
    save_path also writes the PNG to that absolute file path."""
    req: dict[str, Any] = {
        "op": "capture", "view": view, "yaw": yaw, "pitch": pitch, "zoom": zoom,
        "overlays": overlays, "collision": collision, "wireframe": wireframe,
    }
    if objects:
        req["objects"] = [_object_uuid(o) for o in objects]
    auto_excluded = []
    if exclude is not None:
        req["exclude"] = [_object_uuid(o) for o in exclude]
    elif view == "top" or (view == "object" and not objects):
        auto_excluded = js("scene.find('sky').map(o => ({uuid: o.uuid, name: o.name}))") or []
        req["exclude"] = [o["uuid"] for o in auto_excluded]
    if camera is not None:
        req["camera"] = _object_uuid(camera)
    for key, val in (("from", look_from), ("at", look_at), ("size", size_m), ("fov", fov),
                     ("width", width), ("height", height), ("fog", fog)):
        if val is not None:
            req[key] = val

    res = bridge.request(req)
    info = res.get("result")
    if not res.get("ok"):
        raise BridgeError(info or "capture failed")
    if not isinstance(info, dict) or "png" not in info:
        raise BridgeError("This editor build can't take screenshots yet, rebuild and restart it")

    png = base64.b64decode(info.pop("png"))
    if auto_excluded:
        info["autoExcluded"] = [o["name"] for o in auto_excluded]
    if save_path:
        if not os.path.isabs(save_path):
            raise BridgeError("save_path must be an absolute path")
        with open(save_path, "wb") as f:
            f.write(png)
        info["savedTo"] = save_path
    return [Image(data=png, format="png"), json.dumps(info)]


# ---------------------------------------------------------------- scenes

@mcp.tool()
def pyrite_create_scene(name: str, open_scene: bool = True) -> Any:
    """Creates a new empty scene with this name. The open scene is saved first. open_scene=False
    creates it and switches back to the scene that was open."""
    return js(f"scene.newScene({q(name)}, {q(open_scene)})")


@mcp.tool()
def pyrite_rename_scene(name: str, scene_id: int | None = None) -> Any:
    """Renames a scene. Without scene_id it renames the open scene."""
    if scene_id is None:
        return js(f"scene.rename({q(name)})")
    return js(f"scene.rename({int(scene_id)}, {q(name)})")


@mcp.tool()
def pyrite_duplicate_scene(scene_id: int, name: str | None = None) -> Any:
    """Copies a scene (all objects and settings) to a new id. Default name is "<name> Copy"."""
    return js(f"scene.duplicate({int(scene_id)}, {q(name)})")


@mcp.tool()
def pyrite_delete_scene(scene_id: int, force: bool = False) -> Any:
    """Deletes a scene folder from disk. This can't be undone. Refuses the last scene, and the
    boot or reset scene unless force=True. Ask the user before calling this."""
    return js(f"scene.deleteScene({int(scene_id)}, {q(force)})")


@mcp.tool()
def pyrite_scene_settings(patch: dict | None = None) -> Any:
    """Reads the open scene's settings, or changes them when patch is given (JSON merge-patch:
    nested objects merge, arrays such as layers3D are replaced whole). Keys include name,
    fbWidth, fbHeight, fbFormat, clearColor, doClearColor, doClearDepth, renderPipeline,
    frameLimit, filter, audioFreq, physicsTickRate, gravity, renderScale, layers3D/layersPtx/layers2D."""
    if patch is None:
        return js("scene.config()")
    return js(f"const r = scene.setConfig({q(patch)}); history.markChanged('Scene Settings'); r")


@mcp.tool()
def pyrite_project_settings(patch: dict | None = None) -> Any:
    """Reads project settings, or changes them when patch is given (JSON merge-patch). Keys include
    name, romName, sceneIdOnBoot, sceneIdOnReset, debugMenu, collLayer0..7, visLayer0..7,
    romHeader, metadata, pathEmu, pathN64Inst. Call pyrite_save afterwards to write them."""
    if patch is None:
        return js("project.config()")
    return js(f"project.setConfig({q(patch)})")


# ---------------------------------------------------------------- objects

@mcp.tool()
def pyrite_scene_tree(root_uuid: int | None = None, max_depth: int = 3) -> Any:
    """Returns the object hierarchy of the open scene (uuid, name, transform, components, children).
    Use root_uuid to look at one branch; deeper levels are summarised as childCount."""
    return js(f"scene.objects({q(root_uuid)}, {int(max_depth)})")


@mcp.tool()
def pyrite_find_objects(name_contains: str) -> Any:
    """Finds objects whose name contains the text (case-insensitive)."""
    return js(f"scene.find({q(name_contains)}).map(o => ({{uuid: o.uuid, name: o.name, pos: o.pos}}))")


@mcp.tool()
def pyrite_get_object(uuid: int) -> Any:
    """Returns the full serialized JSON of one object, including all component settings.
    The same format can be passed to pyrite_run_js via scene.addJSON(json, parentUUID).
    To change one component's settings use pyrite_set_component instead."""
    return js(f"scene.serialize({int(uuid)})")


@mcp.tool()
def pyrite_list_assets(asset_type: str | None = None, name_contains: str | None = None) -> Any:
    """Lists project assets. asset_type: image, audio, font, model, code_object, code_global,
    prefab, node_graph, music, editor_script. Asset UUIDs are strings."""
    code = f"assets.list({q(asset_type)})"
    if name_contains:
        code += f".filter(a => (a.name + ' ' + a.path).toLowerCase().includes({q(name_contains.lower())}))"
    return js(code)


@mcp.tool()
def pyrite_list_components() -> Any:
    """Lists the component types that can be added to objects."""
    return js("components.list()")


@mcp.tool()
def pyrite_add_object(
    name: str,
    parent_uuid: int | None = None,
    pos: list[float] | None = None,
    rot_euler_deg: list[float] | None = None,
    scale: list[float] | float | None = None,
    components: list[str] | None = None,
) -> Any:
    """Creates an empty object (optionally under a parent, with components like "Light", "Camera",
    "Collider", "Code"). Good for grouping objects or as an empty transform."""
    code = f"const o = scene.create({q(name)}, {q(parent_uuid)});\n"
    code += transform_js("o", pos, rot_euler_deg, None, scale) + "\n"
    for comp in components or []:
        code += f"scene.addComponent(o.uuid, {q(comp)});\n"
    code += f"history.markChanged({q('Add ' + name)});\n" + obj_result()
    return js(code)


def _place(kind: str, asset: str, name, parent_uuid, pos, rot_euler_deg, scale) -> Any:
    asset_type = "model" if kind == "addModel" else "prefab"
    code = FIND_ASSET + f"const a = __findAsset({q(asset)}, {q(asset_type)});\n"
    code += f"const o = scene.{kind}(a.uuid);\n"
    if name:
        code += f"o.name = {q(name)};\n"
    if parent_uuid:
        code += f"scene.move(o.uuid, {int(parent_uuid)}, true);\n"
    code += transform_js("o", pos, rot_euler_deg, None, scale) + "\n"
    code += f"history.markChanged('Add ' + o.name);\n" + obj_result()
    return js(code)


@mcp.tool()
def pyrite_add_model(
    asset: str,
    name: str | None = None,
    parent_uuid: int | None = None,
    pos: list[float] | None = None,
    rot_euler_deg: list[float] | None = None,
    scale: list[float] | float | None = None,
) -> Any:
    """Places a 3D model asset in the scene (same as dragging it in). asset can be the asset UUID,
    file name (with or without extension) or project path. Animated models get the animated
    model component automatically."""
    return _place("addModel", asset, name, parent_uuid, pos, rot_euler_deg, scale)


@mcp.tool()
def pyrite_add_prefab(
    asset: str,
    name: str | None = None,
    parent_uuid: int | None = None,
    pos: list[float] | None = None,
    rot_euler_deg: list[float] | None = None,
    scale: list[float] | float | None = None,
) -> Any:
    """Places an instance of a prefab asset (by UUID, name or path)."""
    return _place("addPrefab", asset, name, parent_uuid, pos, rot_euler_deg, scale)


@mcp.tool()
def pyrite_set_transform(
    uuid: int,
    pos: list[float] | None = None,
    rot_euler_deg: list[float] | None = None,
    rot_quat: list[float] | None = None,
    scale: list[float] | float | None = None,
    name: str | None = None,
) -> Any:
    """Sets position, rotation (euler degrees XYZ, or quaternion [x,y,z,w]), scale and/or name
    of an object. Omitted values stay unchanged."""
    code = f"const o = scene.get({int(uuid)}); if (!o) throw new Error('object not found');\n"
    if name is not None:
        code += f"o.name = {q(name)};\n"
    code += transform_js("o", pos, rot_euler_deg, rot_quat, scale) + "\n"
    code += "history.markChanged('Transform ' + o.name);\n" + obj_result()
    return js(code)


@mcp.tool()
def pyrite_reparent(uuid: int, parent_uuid: int = 0) -> Any:
    """Moves an object under another object (parent_uuid 0 = scene root)."""
    return js(f"const ok = scene.move({int(uuid)}, {int(parent_uuid)}, true);"
              f" if (ok) history.markChanged('Move Object'); ok")


@mcp.tool()
def pyrite_delete_objects(uuids: list[int]) -> Any:
    """Deletes objects (and their children). Undoable with pyrite_undo."""
    code = f"const r = {q(uuids)}.map(u => scene.remove(u));\n"
    code += "history.markChanged('Delete Object');\nr"
    return js(code)


@mcp.tool()
def pyrite_add_component(uuid: int, component: str) -> Any:
    """Adds a component to an object by name ("Light", "Model (Static)", "Collider", ...) or id.
    Returns the new component's UUID. Configure it afterwards with pyrite_set_component."""
    return js(f"const c = scene.addComponent({int(uuid)}, {q(component)});"
              f" history.markChanged('Add Component'); ({{componentUUID: c}})")


@mcp.tool()
def pyrite_get_component(uuid: int, component_uuid: str) -> Any:
    """Returns one component's settings (data) by object uuid and component uuid
    (component uuids are listed by pyrite_scene_tree)."""
    return js(f"scene.getComponent({int(uuid)}, {q(str(component_uuid))})")


@mcp.tool()
def pyrite_set_component(uuid: int, component_uuid: str, data: dict | None = None,
                         name: str | None = None, enabled: bool | None = None) -> Any:
    """Changes a component's settings. data is merge-patched onto the current settings, so pass only
    the fields to change (read them first with pyrite_get_component). Undoable."""
    patch: dict = {}
    if data is not None:
        patch["data"] = data
    if name is not None:
        patch["name"] = name
    if enabled is not None:
        patch["enabled"] = enabled
    return js(f"const r = scene.setComponent({int(uuid)}, {q(str(component_uuid))}, {q(patch)});"
              " history.markChanged('Edit Component'); r")


@mcp.tool()
def pyrite_remove_component(uuid: int, component_uuid: str) -> Any:
    """Removes a component from an object. Undoable."""
    return js(f"scene.removeComponent({int(uuid)}, {q(str(component_uuid))});"
              " history.markChanged('Remove Component'); true")


@mcp.tool()
def pyrite_set_object_props(uuid: int, name: str | None = None, enabled: bool | None = None,
                            selectable: bool | None = None, vis_mask: int | None = None,
                            proportional_scale: bool | None = None) -> Any:
    """Sets object properties other than the transform: name, enabled, selectable,
    visibility layer mask (bit 0 = layer 0) and proportional scaling. Undoable."""
    patch = {k: v for k, v in {"name": name, "enabled": enabled, "selectable": selectable,
                               "visMask": vis_mask, "proportionalScale": proportional_scale}.items()
             if v is not None}
    return js(f"const r = scene.setProps({int(uuid)}, {q(patch)}); history.markChanged('Edit Object'); r")


@mcp.tool()
def pyrite_create_prefab(uuid: int, sub_dir: str | None = None) -> Any:
    """Saves an object (with its children) as a prefab asset and returns the prefab's asset uuid."""
    return js(f"const r = scene.createPrefab({int(uuid)}, {q(sub_dir or '')});"
              " history.markChanged('Create Prefab'); ({prefabUUID: r})")


@mcp.tool()
def pyrite_unpack_prefab(uuid: int) -> Any:
    """Turns a prefab instance into normal, editable scene objects. Undoable."""
    return js(f"const r = scene.unpackPrefab({int(uuid)}); history.markChanged('Unpack Prefab'); r")


# ---------------------------------------------------------------- assets

@mcp.tool()
def pyrite_asset_settings(asset_uuid: str, patch: dict | None = None) -> Any:
    """Reads an asset's import settings, or changes them when patch is given. Fields: format,
    baseScale, baseScaleOverride (0 = auto), gltfBVH, compression, exclude, autoRun,
    wavForceMono, wavResampleRate, wavCompression, fontId, fontCharset, data (merge-patched).
    Call pyrite_save afterwards to write the asset's .conf file."""
    if patch is None:
        return js(f"assets.config({q(str(asset_uuid))})")
    return js(f"assets.setConfig({q(str(asset_uuid))}, {q(patch)})")


@mcp.tool()
def pyrite_create_script(name: str, is_global: bool = False, sub_dir: str | None = None) -> Any:
    """Creates a new C++ script asset from the editor's template. is_global=False makes an
    object script (used with the Code component), True a global script."""
    return js(f"assets.createScript({q(name)}, {q(is_global)}, {q(sub_dir or '')})")


@mcp.tool()
def pyrite_create_node_graph(name: str) -> Any:
    """Creates a new node graph asset and returns its uuid."""
    return js(f"({{uuid: assets.createNodeGraph({q(name)})}})")


@mcp.tool()
def pyrite_select(uuids: list[int]) -> Any:
    """Selects objects in the editor so the user can see what you're referring to."""
    return js(f"scene.select({q(uuids)})")


@mcp.tool()
def pyrite_undo(steps: int = 1) -> Any:
    """Undoes the last change(s) in the editor."""
    return js(f"let n = 0; for (let i = 0; i < {int(steps)}; ++i) if (history.undo()) ++n; n")


@mcp.tool()
def pyrite_save() -> Any:
    """Saves the project and the open scene to disk."""
    js("editor.save()")
    return "saved"


@mcp.tool()
def pyrite_get_log(max_chars: int = 4000) -> Any:
    """Returns the end of the editor log (build output, script errors, warnings)."""
    return js(f"console.read({int(max_chars)})")


BUILD_MARKER = "[mcp] build requested"


def _log_since_marker(max_chars: int = 6000) -> str:
    log = js("console.read(200000)")
    log = log if isinstance(log, str) else json.dumps(log)
    idx = log.rfind(BUILD_MARKER)
    if idx >= 0:
        log = log[idx + len(BUILD_MARKER):]
    return log[-max_chars:].strip()


@mcp.tool()
def pyrite_build(run: bool = False, timeout_s: int = 600) -> Any:
    """Saves, builds the ROM and waits for it to finish, then returns the build output.
    run=True also launches it in the configured emulator (returns once the log goes quiet,
    since the editor counts a running emulator as still busy)."""
    js("editor.save()")
    started = js(f"console.log({q(BUILD_MARKER)}); editor.build({q(run)})")
    if started is False:
        return {"started": False, "log": _log_since_marker()}

    deadline = time.time() + timeout_s
    last_len, quiet_since = -1, time.time()
    time.sleep(0.5)
    while time.time() < deadline:
        if not js("editor.isBuilding()"):
            return {"finished": True, "log": _log_since_marker()}
        if run:
            cur_len = len(js("console.read(200000)"))
            if cur_len != last_len:
                last_len, quiet_since = cur_len, time.time()
            elif time.time() - quiet_since > 8:
                return {"finished": True, "running": True, "log": _log_since_marker()}
        time.sleep(1.0)
    return {"finished": False, "log": _log_since_marker()}


def main() -> None:
    mcp.run()


if __name__ == "__main__":
    main()
