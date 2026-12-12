"""Blender -b --python render_phases.py -- output.png width samples CYCLES

Use a fresh Blender process and an explicit -t count for each observation.
The render interval includes scene synchronization. The PNG is written
after the timed render so output and process shutdown can be measured apart.
"""
import json
import sys
import time

import bpy


output, width, samples, engine = sys.argv[sys.argv.index("--") + 1:]
if engine not in ("CYCLES", "BLENDER_EEVEE_NEXT") or int(width) < 16 or int(samples) < 1:
    raise ValueError("expected output.png width samples CYCLES|BLENDER_EEVEE_NEXT")

scene = bpy.context.scene
scene.render.engine = engine
scene.render.resolution_x = int(width)
scene.render.resolution_y = int(width) * 9 // 16
scene.render.resolution_percentage = 100
scene.render.image_settings.file_format = "PNG"
scene.render.image_settings.color_mode = "RGB"
scene.render.image_settings.color_depth = "8"
scene.render.filepath = output
scene.render.use_persistent_data = False
if engine == "CYCLES":
    scene.cycles.device = "CPU"
    scene.cycles.use_adaptive_sampling = False
    scene.cycles.use_denoising = False
    scene.cycles.samples = int(samples)
    for layer in scene.view_layers:
        layer.cycles.use_denoising = False
    scene.cycles.seed = 0
    scene.cycles.use_animated_seed = False
else:
    scene.eevee.taa_render_samples = int(samples)

print("PREPARED", bpy.app.version_string, bpy.app.build_hash, engine, scene.render.threads, output, flush=True)
start = time.perf_counter()
result = bpy.ops.render.render(write_still=False)
rendered = time.perf_counter()
if "FINISHED" not in result:
    raise RuntimeError(f"render did not finish: {result}")
bpy.data.images["Render Result"].save_render(output, scene=scene)
saved = time.perf_counter()
print("PHASES", json.dumps({"render": rendered - start, "save": saved - rendered}), flush=True)
