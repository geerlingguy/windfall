# SPDX-License-Identifier: GPL-3.0-or-later
"""Our own scene for the video: made from Blender's primitives, no files."""
import math
import random

import bpy


def material(name, color, metallic=0.0, roughness=0.4, glass=0.0, coat=0.0, glow=0.0):
    m = bpy.data.materials.new(name)
    m.use_nodes = True
    b = m.node_tree.nodes["Principled BSDF"]
    b.inputs["Base Color"].default_value = (*color, 1)
    b.inputs["Metallic"].default_value = metallic
    b.inputs["Roughness"].default_value = roughness
    b.inputs["Transmission Weight"].default_value = glass
    b.inputs["Coat Weight"].default_value = coat
    if glow:
        b.inputs["Emission Color"].default_value = (*color, 1)
        b.inputs["Emission Strength"].default_value = glow
    m.diffuse_color, m.metallic, m.roughness = (*color, 1), metallic, roughness
    return m


def add(op, mat, smooth=True, bevel=0.0, **kw):
    op(**kw)
    o = bpy.context.object
    o.data.materials.append(mat)
    if bevel:
        b = o.modifiers.new("Bevel", "BEVEL")
        b.width, b.segments = bevel, 4
    if smooth:
        for p in o.data.polygons:
            p.use_smooth = True
    return o


def light(kind, name, energy, size, location, target, color):
    bpy.ops.object.light_add(type=kind, location=location)
    o = bpy.context.object
    o.name, o.data.energy, o.data.color = name, energy, color
    o.data.size = size
    d = [t - l for t, l in zip(target, location)]
    o.rotation_euler = (math.atan2(math.hypot(d[0], d[1]), -d[2]), 0, math.atan2(d[1], d[0]) - math.pi / 2)


def build():
    for o in list(bpy.data.objects):
        bpy.data.objects.remove(o)
    scene, mesh = bpy.context.scene, bpy.ops.mesh
    add(mesh.primitive_plane_add, material("Floor", (0.10, 0.11, 0.13), roughness=0.22), size=60)
    gold = material("Gold", (1.0, 0.62, 0.22), 1.0, 0.16)
    monkey = add(mesh.primitive_monkey_add, gold, size=2.2, location=(0, 0, 1.18), rotation=(-0.38, 0, 0.25))
    s = monkey.modifiers.new("Subdivision", "SUBSURF")
    s.levels = s.render_levels = 2
    add(mesh.primitive_uv_sphere_add, material("Glass", (0.85, 0.95, 1.0), roughness=0.02, glass=1.0), segments=96, ring_count=48,
        radius=0.75, location=(-2.35, -0.9, 0.75))
    add(mesh.primitive_torus_add, material("Teal", (0.0, 0.32, 0.36), roughness=0.25, coat=1.0), major_segments=96, minor_segments=32,
        major_radius=0.68, minor_radius=0.26, location=(2.3, -0.9, 0.62), rotation=(1.2, 0.25, 0.4))
    add(mesh.primitive_cube_add, material("Red", (0.62, 0.03, 0.03), roughness=0.3, coat=0.6), smooth=False, bevel=0.1, size=1.4,
        location=(-2.2, 2.0, 0.7), rotation=(0, 0, 0.5))
    add(mesh.primitive_uv_sphere_add, material("Chrome", (0.9, 0.9, 0.92), 1.0, 0.04), segments=96, ring_count=48, radius=1.0,
        location=(2.5, 1.9, 1.0))
    random.seed(4)
    small = [material(n, c, m, 0.25, coat=0.5) for n, c, m in (("Blue", (0.03, 0.12, 0.7), 0), ("Orange", (0.9, 0.25, 0.02), 0),
             ("Copper", (0.9, 0.4, 0.25), 1), ("White", (0.8, 0.8, 0.78), 0))]
    for i in range(26):
        a, d, r = random.uniform(0, 2 * math.pi), random.uniform(3.4, 7.5), random.uniform(0.12, 0.3)
        add(mesh.primitive_uv_sphere_add, small[i % 4], segments=48, ring_count=24, radius=r, location=(d * math.cos(a), d * math.sin(a), r))
    aim = (0, 0, 1)
    light("AREA", "Key", 900, 3, (4.5, -4.5, 6), aim, (1.0, 0.93, 0.85))
    light("AREA", "Fill", 350, 5, (-6, -3, 4), aim, (0.55, 0.72, 1.0))
    light("AREA", "Rim", 700, 2, (-1, 6.5, 5), aim, (1.0, 0.75, 0.6))
    bpy.ops.object.camera_add(location=(0.6, -8.6, 2.9), rotation=(1.352, 0, 0.07))
    cam = scene.camera = bpy.context.object
    cam.data.lens = 48
    w = scene.world or bpy.data.worlds.new("World")
    scene.world = w
    w.use_nodes = True
    b = w.node_tree.nodes["Background"]
    b.inputs["Color"].default_value, b.inputs["Strength"].default_value = (0.05, 0.08, 0.14, 1), 0.6
    bpy.ops.object.select_all(action="DESELECT")
    bpy.context.view_layer.objects.active = monkey
    monkey.select_set(True)


def cycles(samples, wanted):
    scene = bpy.context.scene
    prefs = bpy.context.preferences.addons["cycles"].preferences
    prefs.compute_device_type = "METAL"
    prefs.get_devices()
    for d in prefs.devices:
        d.use = d.type == "METAL" and wanted in d.name
    print("[gui] Cycles devices:", [(d.name, d.type, d.use) for d in prefs.devices], "GPU on:", prefs.has_active_device(), flush=True)
    prefs.kernel_optimization_level = "OFF"
    scene.render.engine = "CYCLES"
    c = scene.cycles
    c.device, c.samples, c.preview_samples = "GPU", samples, samples
    c.use_adaptive_sampling = c.use_denoising = c.use_preview_denoising = False
