# Copyright (c) 2027, Aegisub-Hibiki Contributors
# SPDX-License-Identifier: BSD-3-Clause

bl_info = {
    "name": "Aegisub-Hibiki Bridge v2",
    "author": "Aegisub-Hibiki Contributors",
    "version": (2, 0, 0),
    "blender": (3, 6, 0),
    "location": "View3D & Movie Clip Editor > Sidebar (N) > Hibiki",
    "description": "Live frame sync, Movie Clip 2D/Planar tracking, and 3D Camera Plane Projection to Aegisub-Hibiki",
    "category": "Import-Export",
}

import json
import math
import os
import urllib.request
import urllib.error

import bpy
from bpy_extras.object_utils import world_to_camera_view


def _default_state_dir():
    env_dir = os.environ.get("AEGISUB_USER_DIR")
    if env_dir:
        return env_dir
    if os.name == "nt":
        appdata = os.environ.get("APPDATA") or os.path.expanduser("~")
        return os.path.join(appdata, "Aegisub-Hibiki")
    return os.path.join(os.path.expanduser("~"), ".aegisub-hibiki")


def discover_hibiki():
    state_dir = _default_state_dir()
    port = 42062
    token = ""
    inst_path = os.path.join(state_dir, "instances.json")
    tok_path = os.path.join(state_dir, "mcp_token.txt")
    if os.path.isfile(tok_path):
        with open(tok_path, "r", encoding="utf-8") as f:
            token = f.read().strip()
    if os.path.isfile(inst_path):
        try:
            with open(inst_path, "r", encoding="utf-8") as f:
                data = json.load(f)
            instances = data.get("instances") or []
            if instances:
                latest = instances[-1]
                port = int(latest.get("port") or port)
                tp = latest.get("token_path")
                if tp and os.path.isfile(tp):
                    with open(tp, "r", encoding="utf-8") as tf:
                        token = tf.read().strip()
        except Exception:
            pass
    return port, token


def bridge_request(port, token, method, path, payload=None):
    url = f"http://127.0.0.1:{port}{path}"
    data = json.dumps(payload).encode("utf-8") if payload is not None else None
    headers = {"Content-Type": "application/json"}
    if token:
        headers["Authorization"] = f"Bearer {token}"
    req = urllib.request.Request(url, data=data, headers=headers, method=method)
    with urllib.request.urlopen(req, timeout=15) as resp:
        return json.loads(resp.read().decode("utf-8"))


def _extract_ordered_quad_world(obj):
    """Return 4 world-space corner vectors ordered [UL, UR, LR, LL] in object local space."""
    depsgraph = bpy.context.evaluated_depsgraph_get()
    eval_obj = obj.evaluated_get(depsgraph)
    mesh = eval_obj.to_mesh()
    try:
        if len(mesh.vertices) < 4:
            return None
        verts = [v.co.copy() for v in mesh.vertices]
        xs = [v.x for v in verts]
        ys = [v.y for v in verts]
        zs = [v.z for v in verts]
        cz = 0.5 * (min(zs) + max(zs))

        targets = [
            (min(xs), max(ys), cz),
            (max(xs), max(ys), cz),
            (max(xs), min(ys), cz),
            (min(xs), min(ys), cz),
        ]
        mw = eval_obj.matrix_world
        corners = []
        for tx, ty, tz in targets:
            best = min(verts, key=lambda v: (v.x - tx) ** 2 + (v.y - ty) ** 2 + (v.z - tz) ** 2)
            corners.append(mw @ best)
        return corners
    finally:
        eval_obj.to_mesh_clear()


def _on_frame_change(scene):
    props = getattr(scene, "hibiki_bridge", None)
    if not props or not props.live_sync:
        return
    try:
        bridge_request(
            props.port,
            props.token,
            "POST",
            "/bridge/v1/seek",
            {"frame": int(scene.frame_current) + int(props.frame_offset)},
        )
    except Exception:
        pass


class HibikiBridgeProps(bpy.types.PropertyGroup):
    port: bpy.props.IntProperty(name="Port", default=42062, min=1024, max=65535)
    token: bpy.props.StringProperty(name="Token", default="", subtype="PASSWORD")
    frame_offset: bpy.props.IntProperty(name="Frame Offset", default=0)
    live_sync: bpy.props.BoolProperty(name="Live Frame Sync", default=False)
    target_mode: bpy.props.EnumProperty(
        name="Target",
        items=[
            ("text_and_clip", "Text + \\clip", "Track subtitle text and \\clip/\\iclip masks together"),
            ("text_only", "Text Only", "Track subtitle text only"),
            ("clip_only", "\\clip Mask Only", "Keep text static and only track \\clip/\\iclip"),
        ],
        default="text_and_clip",
    )
    relative_mode: bpy.props.BoolProperty(name="Relative to Current Frame", default=True)
    bake_vector: bpy.props.BoolProperty(name="Bake \\p1 Vertices", default=False)
    use_nofax: bpy.props.BoolProperty(name="NoFax \\org", default=False)
    status_text: bpy.props.StringProperty(name="Status", default="Not connected")


class HIBIKI_OT_discover(bpy.types.Operator):
    bl_idname = "hibiki.discover"
    bl_label = "Auto Connect"

    def execute(self, context):
        props = context.scene.hibiki_bridge
        port, token = discover_hibiki()
        props.port = port
        props.token = token
        try:
            res = bridge_request(port, token, "GET", "/bridge/v1/health")
            props.status_text = f"Connected: {res.get('instance_id', 'ok')}"
        except Exception as e:
            props.status_text = f"Error: {e}"
        return {"FINISHED"}


class HIBIKI_OT_sync_frame(bpy.types.Operator):
    bl_idname = "hibiki.sync_frame"
    bl_label = "Sync Current Frame"

    def execute(self, context):
        props = context.scene.hibiki_bridge
        if not props.token:
            props.port, props.token = discover_hibiki()
        frame = int(context.scene.frame_current) + int(props.frame_offset)
        try:
            res = bridge_request(props.port, props.token, "POST", "/bridge/v1/seek", {"frame": frame})
            props.status_text = f"Synced frame {frame}" if res.get("ok") else res.get("error", "Failed")
        except Exception as e:
            props.status_text = f"Error: {e}"
        return {"FINISHED"}


class HIBIKI_OT_push_clip_track(bpy.types.Operator):
    bl_idname = "hibiki.push_clip_track"
    bl_label = "Push 2D / Planar Track -> Aegisub"
    bl_description = "Push active Movie Clip Planar Track (4-pt Corner Pin) or selected 1/2-point 2D Trackers directly to Aegisub-Hibiki"

    def execute(self, context):
        scene = context.scene
        props = scene.hibiki_bridge
        if not props.token:
            props.port, props.token = discover_hibiki()

        space = getattr(context, "space_data", None)
        clip = getattr(space, "clip", None) if space and space.type == "CLIP_EDITOR" else None
        if clip is None and len(bpy.data.movieclips) > 0:
            clip = bpy.data.movieclips[0]
        if clip is None:
            props.status_text = "Open a movie clip first"
            return {"CANCELLED"}

        w, h = int(clip.size[0]), int(clip.size[1])
        fps = float(scene.render.fps / scene.render.fps_base)
        tracking = clip.tracking
        obj = tracking.objects.active
        f_start = int(scene.frame_start)
        f_end = int(scene.frame_end)
        ref_frame = int(scene.frame_current)

        # 1. Prefer active Planar Track (4-corner homography / perspective!)
        plane_track = obj.plane_tracks.active if obj and len(obj.plane_tracks) > 0 else None
        if plane_track is not None:
            frames = []
            for f in range(f_start, f_end + 1):
                pm = plane_track.markers.find_frame(f)
                if pm is None:
                    continue
                # Blender plane marker corners: [0]=BL, [1]=BR, [2]=TR, [3]=TL in normalized bottom-left space
                c = pm.corners
                def to_px(pt):
                    return [float(pt[0] * w), float((1.0 - pt[1]) * h)]
                frames.append({
                    "frame": f,
                    "ul": to_px(c[3]),
                    "ur": to_px(c[2]),
                    "lr": to_px(c[1]),
                    "ll": to_px(c[0]),
                })
            if frames:
                payload = {
                    "mode": "corner_pin",
                    "source_width": w,
                    "source_height": h,
                    "fps": fps,
                    "frame_offset": int(props.frame_offset),
                    "reference_frame": ref_frame,
                    "relative_mode": bool(props.relative_mode),
                    "target_mode": props.target_mode,
                    "bake_vector": bool(props.bake_vector),
                    "use_nofax": bool(props.use_nofax),
                    "frames": frames,
                }
                try:
                    res = bridge_request(props.port, props.token, "POST", "/bridge/v1/track/apply", payload)
                    props.status_text = f"Planar: {res.get('applied_frames', 0)} frames" if res.get("ok") else res.get("error", "Failed")
                except Exception as e:
                    props.status_text = f"Error: {e}"
                return {"FINISHED"}

        # 2. Otherwise use selected 2D marker tracks (1 point = position, 2+ points = pos + scale + rotation)
        sel_tracks = [t for t in obj.tracks if t.select] if obj else []
        if not sel_tracks and obj and obj.tracks.active:
            sel_tracks = [obj.tracks.active]
        if not sel_tracks:
            props.status_text = "Select 1-2 trackers or a Plane Track"
            return {"CANCELLED"}

        def get_pt_px(trk, frame_n):
            mk = trk.markers.find_frame(frame_n)
            if mk is None or mk.mute:
                return None
            return (float(mk.co.x * w), float((1.0 - mk.co.y) * h))

        frames = []
        ref_dist = None
        ref_angle = None
        if len(sel_tracks) >= 2:
            p0 = get_pt_px(sel_tracks[0], ref_frame)
            p1 = get_pt_px(sel_tracks[1], ref_frame)
            if p0 and p1:
                dx, dy = p1[0] - p0[0], p1[1] - p0[1]
                ref_dist = max(1e-3, math.hypot(dx, dy))
                ref_angle = math.degrees(math.atan2(dy, dx))

        for f in range(f_start, f_end + 1):
            if len(sel_tracks) >= 2:
                p0 = get_pt_px(sel_tracks[0], f)
                p1 = get_pt_px(sel_tracks[1], f)
                if not p0 or not p1:
                    continue
                cx = 0.5 * (p0[0] + p1[0])
                cy = 0.5 * (p0[1] + p1[1])
                dx, dy = p1[0] - p0[0], p1[1] - p0[1]
                dist = max(1e-3, math.hypot(dx, dy))
                ang = math.degrees(math.atan2(dy, dx))
                if ref_dist is None:
                    ref_dist = dist
                    ref_angle = ang
                sc = (dist / ref_dist) * 100.0
                rot = ang - ref_angle
                frames.append({"frame": f, "pos": [cx, cy], "scale": [sc, sc], "rot": rot})
            else:
                p0 = get_pt_px(sel_tracks[0], f)
                if not p0:
                    continue
                frames.append({"frame": f, "pos": [p0[0], p0[1]], "scale": [100.0, 100.0], "rot": 0.0})

        if not frames:
            props.status_text = "No valid tracked markers in frame range"
            return {"CANCELLED"}

        payload = {
            "mode": "transform",
            "source_width": w,
            "source_height": h,
            "fps": fps,
            "frame_offset": int(props.frame_offset),
            "reference_frame": ref_frame,
            "relative_mode": bool(props.relative_mode),
            "target_mode": props.target_mode,
            "bake_vector": bool(props.bake_vector),
            "frames": frames,
        }
        try:
            res = bridge_request(props.port, props.token, "POST", "/bridge/v1/track/apply", payload)
            props.status_text = f"2D Track: {res.get('applied_frames', 0)} frames" if res.get("ok") else res.get("error", "Failed")
        except Exception as e:
            props.status_text = f"Error: {e}"
        return {"FINISHED"}


class HIBIKI_OT_project_plane(bpy.types.Operator):
    bl_idname = "hibiki.project_plane"
    bl_label = "Project 3D Plane -> Aegisub"
    bl_description = "Project selected 3D plane/quad through the active camera across the frame range and send to Aegisub-Hibiki"

    def execute(self, context):
        scene = context.scene
        props = scene.hibiki_bridge
        if not props.token:
            props.port, props.token = discover_hibiki()
        cam = scene.camera
        obj = context.active_object
        if not cam or not obj or obj.type != "MESH":
            props.status_text = "Select a Mesh plane with an active Camera"
            return {"CANCELLED"}

        render = scene.render
        res_x = int(render.resolution_x * render.resolution_percentage / 100.0)
        res_y = int(render.resolution_y * render.resolution_percentage / 100.0)
        saved_frame = scene.frame_current

        projected = []
        try:
            for f in range(scene.frame_start, scene.frame_end + 1):
                scene.frame_set(f)
                corners_w = _extract_ordered_quad_world(obj)
                if not corners_w:
                    continue
                px_quad = []
                behind = False
                for cw in corners_w:
                    ndc = world_to_camera_view(scene, cam, cw)
                    if ndc.z <= 0.0:
                        behind = True
                        break
                    px_quad.append([float(ndc.x * res_x), float((1.0 - ndc.y) * res_y)])
                if behind:
                    continue
                projected.append({
                    "frame": f + int(props.frame_offset),
                    "ul": px_quad[0],
                    "ur": px_quad[1],
                    "lr": px_quad[2],
                    "ll": px_quad[3],
                })
        finally:
            scene.frame_set(saved_frame)

        if not projected:
            props.status_text = "No visible frames projected"
            return {"CANCELLED"}

        payload = {
            "source_width": res_x,
            "source_height": res_y,
            "fps": float(render.fps / render.fps_base),
            "reference_frame": saved_frame + int(props.frame_offset),
            "relative_mode": False,
            "target_mode": props.target_mode,
            "bake_vector": bool(props.bake_vector),
            "use_nofax": bool(props.use_nofax),
            "frames": projected,
        }
        try:
            res = bridge_request(props.port, props.token, "POST", "/bridge/v1/camera/project", payload)
            props.status_text = f"Projected {res.get('applied_frames', 0)} frames" if res.get("ok") else res.get("error", "Failed")
        except Exception as e:
            props.status_text = f"Error: {e}"
        return {"FINISHED"}


def _draw_common_panel(layout, props, is_clip_editor):
    row = layout.row(align=True)
    row.prop(props, "port")
    row.operator("hibiki.discover", icon="LINKED")
    layout.prop(props, "frame_offset")
    layout.prop(props, "live_sync")
    layout.operator("hibiki.sync_frame", icon="TIME")
    layout.separator()
    layout.prop(props, "target_mode")
    if is_clip_editor:
        layout.prop(props, "relative_mode")
    layout.prop(props, "bake_vector")
    layout.prop(props, "use_nofax")
    if is_clip_editor:
        layout.operator("hibiki.push_clip_track", icon="TRACKING")
    else:
        layout.operator("hibiki.project_plane", icon="CAMERA_DATA")
    layout.label(text=props.status_text)


class HIBIKI_PT_view3d_panel(bpy.types.Panel):
    bl_label = "Aegisub-Hibiki Bridge"
    bl_idname = "HIBIKI_PT_view3d_panel"
    bl_space_type = "VIEW_3D"
    bl_region_type = "UI"
    bl_category = "Hibiki"

    def draw(self, context):
        _draw_common_panel(self.layout, context.scene.hibiki_bridge, is_clip_editor=False)


class HIBIKI_PT_clip_panel(bpy.types.Panel):
    bl_label = "Aegisub-Hibiki Bridge"
    bl_idname = "HIBIKI_PT_clip_panel"
    bl_space_type = "CLIP_EDITOR"
    bl_region_type = "UI"
    bl_category = "Hibiki"

    def draw(self, context):
        _draw_common_panel(self.layout, context.scene.hibiki_bridge, is_clip_editor=True)


CLASSES = (
    HibikiBridgeProps,
    HIBIKI_OT_discover,
    HIBIKI_OT_sync_frame,
    HIBIKI_OT_push_clip_track,
    HIBIKI_OT_project_plane,
    HIBIKI_PT_view3d_panel,
    HIBIKI_PT_clip_panel,
)


def register():
    for cls in CLASSES:
        bpy.utils.register_class(cls)
    bpy.types.Scene.hibiki_bridge = bpy.props.PointerProperty(type=HibikiBridgeProps)
    if _on_frame_change not in bpy.app.handlers.frame_change_post:
        bpy.app.handlers.frame_change_post.append(_on_frame_change)


def unregister():
    if _on_frame_change in bpy.app.handlers.frame_change_post:
        bpy.app.handlers.frame_change_post.remove(_on_frame_change)
    del bpy.types.Scene.hibiki_bridge
    for cls in reversed(CLASSES):
        bpy.utils.unregister_class(cls)


if __name__ == "__main__":
    register()
