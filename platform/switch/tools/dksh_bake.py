#!/usr/bin/env python3
"""Bakes Godot's Vulkan-flavoured GLSL into deko3d shaders (DKSH) with `uam`.

This is the host side of P5: it is run at export time, never on the console.

Godot's RenderingDevice shaders are Vulkan GLSL, but `uam` drives the NVIDIA OpenGL
compiler and rejects Vulkan-only syntax. Three rewrites are therefore applied before
compiling, and the driver binds resources to the resulting flat slots:

  * `layout(set = S, binding = B)` -> `layout(binding = <flat slot>)`
    Each resource class gets its own slot space, matching `Deko3DCommon`:
        uniform buffers   0..13   -> dkCmdBufBindUniformBuffers(stage, slot, ...)
        storage buffers   0..15   -> dkCmdBufBindStorageBuffers(stage, slot, ...)
        textures          0..31   -> dkCmdBufBindTextures(stage, slot, handle)
        images            0..7    -> dkCmdBufBindImages(stage, slot, handle)
  * `layout(push_constant)` blocks become a uniform buffer in the reserved push-constant
    slot (14), with std140 layout so its offsets match what the driver uploads.
  * `gl_VertexIndex`/`gl_InstanceIndex` are GLSL 460 builtins; `uam` only knows the
    `gl_VertexID`/`gl_InstanceID` spellings.

The per-shader slot assignment is returned as `binding_map` so that the export step can
store it in the shader container for the driver to bind against.
"""

import os
import re
import subprocess
import tempfile

STAGE_ARGS = {
    "vert": "vert",
    "frag": "frag",
    "comp": "comp",
    "tese": "tess_eval",
    "tesc": "tess_ctrl",
    "geom": "geom",
}

SLOT_LIMITS = {
    "ubo": 14,
    "push": 1,
    "ssbo": 16,
    "texture": 32,
    "image": 8,
}

PUSH_CONSTANT_SLOT = 14

_LAYOUT_BINDING = re.compile(r"layout\s*\(([^)]*)\)")
_SET_BINDING = re.compile(r"\bset\s*=\s*(\d+)")


def _classify(declaration):
    """Classifies the resource declared after a layout qualifier."""
    if "sampler" in declaration or "texture" in declaration:
        return "texture"
    if re.search(r"\bimage\w*\b", declaration):
        return "image"
    if re.search(r"\bbuffer\b", declaration):
        return "ssbo"
    if "uniform" in declaration:
        return "ubo"
    return None


def flatten(source, stage):
    """Rewrites Vulkan GLSL into the flat-binding GLSL that `uam` accepts."""
    source = re.sub(r"#version\s+450", "#version 460", source)
    source = source.replace("gl_VertexIndex", "gl_VertexID")
    source = source.replace("gl_InstanceIndex", "gl_InstanceID")

    slots = {key: 0 for key in SLOT_LIMITS}
    binding_map = {}

    def replace_layout(match):
        qualifier = match.group(1)

        # Look at what follows the qualifier to know the resource class.
        tail = source[match.end() : match.end() + 200]
        declaration = tail.split(";", 1)[0]

        if "push_constant" in qualifier:
            slot = PUSH_CONSTANT_SLOT
            binding_map["push_constant"] = slot
            # std140 keeps the offsets the engine uploads; std430 would not.
            return "layout(std140, binding = %d)" % slot

        set_match = _SET_BINDING.search(qualifier)
        resource = _classify(declaration)
        if set_match is None or resource is None:
            # Not a descriptor (vertex input, fragment output, constant_id, ...).
            return "layout(%s)" % qualifier

        binding = re.search(r"\bbinding\s*=\s*(\d+)", qualifier)
        binding_value = int(binding.group(1)) if binding else 0

        slot = slots[resource]
        slots[resource] += 1
        if slot >= SLOT_LIMITS[resource]:
            raise RuntimeError("%s: more than %d %s bindings" % (stage, SLOT_LIMITS[resource], resource))

        binding_map["%d:%d" % (int(set_match.group(1)), binding_value)] = slot
        binding_map.setdefault(resource, []).append(slot)

        # `set` is meaningless in GLSL, `binding` becomes the flat slot.
        return "layout(binding = %d)" % slot

    source = _LAYOUT_BINDING.sub(replace_layout, source)
    return source, binding_map


def dksh_header(data):
    """Parses the `.dksh` header produced by `uam`."""
    if len(data) < 24 or data[:4] != b"DKSH":
        raise RuntimeError("not a DKSH file")
    magic, header_size, control_size, code_size, programs_offset, program_count = (
        int.from_bytes(data[i : i + 4], "little") for i in range(0, 24, 4)
    )
    return {
        "magic": magic,
        "header_size": header_size,
        "control_size": control_size,
        "code_size": code_size,
        "programs_offset": programs_offset,
        "program_count": program_count,
    }


def bake_stage(source, stage, uam_path, extra_args=()):
    """Compiles one stage and returns (dksh bytes, binding map)."""
    glsl, binding_map = flatten(source, stage)

    with tempfile.TemporaryDirectory() as tmp:
        glsl_path = os.path.join(tmp, "stage.glsl")
        out_path = os.path.join(tmp, "stage.dksh")
        with open(glsl_path, "w") as f:
            f.write(glsl)

        command = [uam_path, "-s", STAGE_ARGS[stage], "-o", out_path] + list(extra_args) + [glsl_path]
        result = subprocess.run(command, capture_output=True, text=True)
        if result.returncode != 0 or not os.path.exists(out_path):
            raise RuntimeError("uam failed for %s:\n%s%s" % (stage, result.stdout, result.stderr))

        with open(out_path, "rb") as f:
            data = f.read()

    dksh_header(data)  # validates the payload the driver will receive
    return data, binding_map


def bake(shader_name, stage_sources, uam_path):
    """Compiles every stage of a shader. Returns (per-stage DKSH, binding map)."""
    stages = {}
    binding_map = {}
    for stage, source in stage_sources.items():
        if not source:
            continue
        stages[stage], stage_map = bake_stage(source, stage, uam_path)
        binding_map[stage] = stage_map
    return stages, binding_map
