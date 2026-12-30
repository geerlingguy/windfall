# SPDX-License-Identifier: GPL-3.0-or-later
"""Blender's window with a Cycles render of our scene and its statistics, set up by script. film.py -- OUT CPU|GPU|VIEWS WIDTH HEIGHT SAMPLES [stay]"""
import os
import sys
import time
import traceback

import bpy

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import scene as ours

args = sys.argv[sys.argv.index("--") + 1:]
out, device, width, height, samples = args[0], args[1], int(args[2]), int(args[3]), int(args[4])


def say(*a):
    print("[gui]", *a, flush=True)


def shown(name):
    """the name that Cycles 4.2 accepts has the card's own in it"""
    return name[name.index("(") + 1:name.rindex(")")] if name.startswith("AMD (") else name


def draw_devices(self, layout, device_type, devices):
    box = layout.box()
    for d in devices:
        box.prop(d, "use", text=shown(d.name))


def shot(name):
    bpy.ops.screen.screenshot(filepath=os.path.join(out, name + ".png"))


def views(w, scene):
    a = next(a for a in w.screen.areas if a.type == "VIEW_3D")
    region = next(x for x in a.regions if x.type == "WINDOW")
    space = a.spaces.active
    space.overlay.show_overlays = False
    space.shading.use_scene_lights = space.shading.use_scene_world = True
    with bpy.context.temp_override(window=w, area=a, region=region):
        bpy.ops.view3d.view_center_camera()
    import gpu
    say("GPU:", gpu.platform.vendor_get(), "|", gpu.platform.renderer_get(), "|", gpu.platform.device_type_get(), "|", gpu.platform.version_get())
    for name, engine, kind in (("eevee", "BLENDER_EEVEE_NEXT", "RENDERED"), ("material", "BLENDER_EEVEE_NEXT", "MATERIAL")):
        scene.render.engine = engine
        space.shading.type = kind
        yield 25
        times = []
        for i in range(40):
            t = time.perf_counter()
            with bpy.context.temp_override(window=w, area=a, region=region):
                bpy.ops.wm.redraw_timer(type="DRAW_WIN_SWAP", iterations=1)
            times.append(time.perf_counter() - t)
        say(f"{name}: {sorted(times)[20] * 1e3:.1f} ms a frame, window {w.width}x{w.height}, {scene.render.engine}")
        yield 2
        shot(name)
        yield 1
    say("done")
    bpy.ops.wm.quit_blender()


def steps():
    w = bpy.context.window_manager.windows[0]
    yield 1
    ours.build()
    ours.cycles(samples)
    scene = bpy.context.scene
    r = scene.render
    r.resolution_x, r.resolution_y, r.resolution_percentage = width, height, 100
    scene.cycles.device = "CPU" if device == "CPU" else "GPU"
    scene.view_settings.look = "AgX - Medium High Contrast"
    prefs = bpy.context.preferences
    type(prefs.addons["cycles"].preferences)._draw_devices = draw_devices
    for a in w.screen.areas:
        if a.type == "PROPERTIES":
            a.spaces.active.context = "RENDER"
        if a.type == "VIEW_3D":
            a.spaces.active.region_3d.view_perspective = "CAMERA"
            a.spaces.active.shading.type = "SOLID"
    prefs.view.render_display_type = "AREA"
    if device == "VIEWS":
        yield from views(w, scene)
        return
    # the outliner's place shows Cycles' device, as the preferences do
    a = next(a for a in w.screen.areas if a.type == "OUTLINER")
    a.type = "PREFERENCES"
    prefs.active_section = "SYSTEM"
    yield 2
    say(f"render {width}x{height}, {samples} samples, {device}")
    start = time.time()
    done = []
    bpy.app.handlers.render_complete.append(lambda *a: done.append(time.time()))
    bpy.app.handlers.render_cancel.append(lambda *a: done.append(0))
    with bpy.context.temp_override(window=w):
        bpy.ops.render.render("INVOKE_DEFAULT")
    halfway = False
    while not done:
        yield 0.5
        if not halfway and time.time() - start > 8:
            halfway = True
            shot("running")
    say(f"{device}: {done[0] - start:.1f} s with everything around it" if done[0] else "CANCELLED")
    yield 2
    for a in w.screen.areas:
        if a.type == "IMAGE_EDITOR":
            region = next(x for x in a.regions if x.type == "WINDOW")
            with bpy.context.temp_override(window=w, area=a, region=region):
                bpy.ops.image.view_all(fit_view=True)
    yield 2
    shot("window")
    bpy.data.images["Render Result"].save_render(os.path.join(out, "render.png"))
    say("done")
    if "stay" not in args:
        yield 1
        bpy.ops.wm.quit_blender()


run = steps()


def tick():
    try:
        return next(run)
    except StopIteration:
        return None
    except Exception:
        traceback.print_exc()
        say("FAILED")
        return None


bpy.context.preferences.view.show_splash = False
bpy.context.preferences.use_preferences_save = False
bpy.app.timers.register(tick, first_interval=3)
