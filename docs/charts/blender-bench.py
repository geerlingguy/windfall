# SPDX-License-Identifier: GPL-3.0-or-later
"""The part of blender-bench.sh that runs inside Blender: DIR cpu|apple|card|picture RUNS NAME --warm-up"""
import hashlib
import os
import sys
import time

import bpy
import numpy

SAMPLES = 128
SCENE_SUM = "3e27ea4c59556c5bafad4de86babe3fd6ba84240e362194c01eea948230420af"  # the charts' scene: results with another one don't compare
VERSION = "4.2.0"

folder, what, runs, name = sys.argv[sys.argv.index("--") + 1:][:4]
here = os.path.dirname(os.path.abspath(__file__))
scenes = os.path.join(here, "..", "..", "renderer", "test", "blender")


def say(*a):
    print("[bench]", *a, flush=True)


def fail(why):
    say("FAILED:", why)
    sys.exit(1)


def pixels(path):
    image = bpy.data.images.load(path)
    image.colorspace_settings.name = "Non-Color"
    values = numpy.empty(len(image.pixels), dtype=numpy.float32)
    image.pixels.foreach_get(values)
    return values


def render(samples):
    scene.cycles.samples = samples
    start = time.perf_counter()
    bpy.ops.render.render()
    return time.perf_counter() - start


if bpy.app.version_string.split()[0] != VERSION:
    fail(f"this is Blender {bpy.app.version_string}, the charts use {VERSION}")
with open(os.path.join(scenes, "scene.py"), "rb") as f:
    if hashlib.sha256(f.read()).hexdigest() != SCENE_SUM:
        fail("scene.py isn't the charts' version")
sys.path.insert(0, scenes)
import scene as ours  # noqa: E402

ours.build()
scene = bpy.context.scene
r, c = scene.render, scene.cycles
r.resolution_x, r.resolution_y, r.resolution_percentage = 1920, 1080, 100
r.image_settings.file_format = "PNG"
gpu = what in ("apple", "card")
if gpu:
    wanted = "Apple" if what == "apple" else name
    ours.cycles(SAMPLES, wanted)
    prefs = bpy.context.preferences.addons["cycles"].preferences
    used = [d.name for d in prefs.devices if d.use]
    if len(used) != 1 or not prefs.has_active_device():
        fail(f"Cycles must have one GPU with {wanted!r} in its name. It found {[d.name for d in prefs.devices if d.type != 'CPU']}")
    device = used[0]
    if what == "apple":
        prefs.kernel_optimization_level = "FULL"  # Blender's default, only for Apple's GPUs; the cards' kernels are compiled for the scene anyway
else:
    r.engine, c.device = "CYCLES", "CPU"
    c.use_adaptive_sampling = c.use_denoising = False
    device = f"CPU, {os.cpu_count()} threads"
c.seed = 0
c.use_light_tree = False  # Cycles has none on a card, and turns it off there without a word

say(f"Blender {VERSION}, {device}")
if what == "picture":
    times = [render(SAMPLES)]
else:
    say(f"first start, 1 sample: {render(1):.2f} s, not counted")
    times = []
    for i in range(int(runs)):
        times.append(render(SAMPLES))
        say(f"run {i + 1}: {times[-1]:.2f} s")
picture = os.path.join(folder, "cpu.png" if not gpu else what + ".png")
bpy.data.images["Render Result"].save_render(picture)

if gpu:
    apart = float(numpy.abs(pixels(picture) - pixels(os.path.join(folder, "cpu.png"))).mean()) * 255
    say(f"mean difference from the CPU's picture: {apart:.4f} of 255")
    if apart > 0.5:
        fail("this isn't the CPU's picture")
if what != "picture":
    best = min(times)
    say(f"RESULT {device}: {SAMPLES * 60 / best:.1f} samples per minute ({best:.2f} s)")
time.sleep(2)  # Blender can abort when it quits right after a render on a card
