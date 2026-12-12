"""Exercise Blender's edit operators and verify the resulting file from disk."""

import os
import sys
import traceback

import bpy


def edit_and_verify():
    path = sys.argv[sys.argv.index("--") + 1]
    if os.path.exists(path):
        raise FileExistsError(path)
    if not bpy.app.background and not any(
        area.type == "VIEW_3D" for window in bpy.context.window_manager.windows
        for area in window.screen.areas
    ):
        raise RuntimeError("no live 3D viewport")
    cube = bpy.context.active_object
    if cube is None or cube.type != "MESH" or len(cube.data.vertices) != 8:
        raise RuntimeError("expected the factory cube")
    print("ALCHEMY EDIT begin", "background" if bpy.app.background else "viewport", flush=True)
    cube.name = "AlchemyEditedCube"
    bpy.ops.object.mode_set(mode="EDIT")
    bpy.ops.mesh.select_all(action="SELECT")
    bpy.ops.mesh.subdivide(number_cuts=1)
    bpy.ops.object.mode_set(mode="OBJECT")
    cube.location.x = 2.5
    if len(cube.data.vertices) != 26 or len(cube.data.polygons) != 24:
        raise RuntimeError("subdivision failed")
    # Blender refuses to append a library from its current file.
    if "FINISHED" not in bpy.ops.wm.save_as_mainfile(filepath=path, check_existing=False, copy=True):
        raise RuntimeError("save failed")
    # Load a distinct object so references into the live scene cannot pass.
    with bpy.data.libraries.load(path, link=False) as (_, loaded):
        loaded.objects = [cube.name]
    copy = loaded.objects[0]
    if (copy is None or copy == cube or copy.location.x != 2.5 or
            len(copy.data.vertices) != 26 or len(copy.data.polygons) != 24):
        raise RuntimeError("file did not preserve the edited mesh")
    print("ALCHEMY EDIT verified", path, flush=True)


def on_viewport_ready():
    try:
        edit_and_verify()
    except Exception:
        traceback.print_exc()
    finally:
        bpy.ops.wm.quit_blender()


if bpy.app.background:
    edit_and_verify()
else:
    bpy.app.timers.register(on_viewport_ready, first_interval=2.0)
