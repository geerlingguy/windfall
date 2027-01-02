# SPDX-License-Identifier: GPL-3.0-or-later
"""Blender's window with a Cycles render of our scene and its statistics, set up by script. window.py -- OUT CPU|GPU WIDTH HEIGHT SAMPLES CARD [stay], started by window.sh"""
import os
import sys
import time
import traceback

import bpy

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import scene as ours

args = sys.argv[sys.argv.index("--") + 1:]
out, device, width, height, samples, card = args[0], args[1], int(args[2]), int(args[3]), int(args[4]), args[5]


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


def steps():
    w = bpy.context.window_manager.windows[0]
    yield 1
    ours.build()
    ours.cycles(samples, card)
    scene = bpy.context.scene
    r = scene.render
    r.resolution_x, r.resolution_y, r.resolution_percentage = width, height, 100
    scene.cycles.device = device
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
    bpy.ops.screen.userpref_show()
    prefs.active_section = "SYSTEM"
    yield 3
    p = bpy.context.window_manager.windows[-1]
    with bpy.context.temp_override(window=p):
        bpy.ops.screen.screenshot(filepath=os.path.join(out, "preferences.png"))
        if "stay" not in args:
            bpy.ops.wm.window_close()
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
