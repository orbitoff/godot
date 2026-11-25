#!/usr/bin/env python3
"""Bakes Godot's Vulkan-flavoured GLSL into deko3d shaders (DKSH) with `uam`.

This is the host side of P5: it is run at export time, never on the console.

Godot's RenderingDevice shaders are Vulkan GLSL, but `uam` drives the NVIDIA OpenGL
compiler and rejects Vulkan-only syntax. Rewrites applied before compiling:

  * `layout(set = S, binding = B)` -> `layout(binding = <flat slot>)`
    Each resource class gets its own slot space, matching `Deko3DCommon`:
        uniform buffers   0..13
        storage buffers   0..15
        textures          0..31
        images            0..7
  * `layout(push_constant)` blocks become a uniform buffer in the reserved slot (14).
  * `layout(constant_id = N)` spec constants lose the qualifier (no specialization support, so the
    declared default is what gets baked).
  * Vulkan's separate `uniform texture2D` + `uniform sampler` pairs are merged into combined samplers.
  * 16-bit types and extensions, `buffer` qualifier order, GLSL 460 builtins.

The slot assignment and texture/sampler pairing are returned so the driver binds resources to the same
slots the baked shader expects.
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

_LAYOUT = r"layout\s*\(([^)]*)\)"
_LAYOUT_BINDING = re.compile(_LAYOUT)
_SET_BINDING = re.compile(r"\bset\s*=\s*(\w+)")

_TEXTURE_TYPES = {
    "texture2D": "sampler2D",
    "itexture2D": "isampler2D",
    "utexture2D": "usampler2D",
    "texture3D": "sampler3D",
    "itexture3D": "isampler3D",
    "utexture3D": "usampler3D",
    "textureCube": "samplerCube",
    "itextureCube": "isamplerCube",
    "utextureCube": "usamplerCube",
    "texture2DArray": "sampler2DArray",
    "itexture2DArray": "isampler2DArray",
    "utexture2DArray": "usampler2DArray",
    "textureCubeArray": "samplerCubeArray",
    "texture2DMS": "sampler2DMS",
}

# `uniform sampler NAME;` / `uniform sampler NAME[N];`, optionally preceded by a layout qualifier.
_SAMPLER_DECLARATION = re.compile(
    r"^[ \t]*(?:layout\s*\([^)]*\)\s*)?uniform\s+sampler\s+(\w+)(\s*\[[^\]]*\])?[ \t]*;[ \t]*$",
    re.MULTILINE,
)

# `sampler3D(tex_array[i], sampler_or_index)`: the second argument is a sampler object in Vulkan, but
# Godot's own compiler also accepts a *slot index* there.
# Shadow constructors are rewritten into helper calls, so they are excluded from the generic collapse.
_COMBINED_CTOR_CALL = re.compile(
    r"((?:i|u)?sampler(?!\w*Shadow)\w*)\s*\(\s*(.+?)\s*,\s*([^(),]+?)\s*\)"
)

_COMBINED_CTOR = re.compile(r"((?:i|u)?sampler\w*)\s*\(\s*(.+?)\s*,\s*([^(),]+?)\s*\)")


def _body_after(source, pos):
    """Returns the brace-delimited block that starts at or after `pos`, i.e. the function body."""
    open_index = source.find("{", pos)
    if open_index < 0:
        return ""
    depth = 0
    index = open_index
    while index < len(source):
        char = source[index]
        if char == "{":
            depth += 1
        elif char == "}":
            depth -= 1
            if depth == 0:
                return source[open_index : index + 1]
        index += 1
    return source[open_index:]


def _merge_in_functions(source):
    """Resolves separate samplers for function parameters.

    Shadow-ness is a property of the use site, and the same parameter name can be a shadow sampler in one
    function and a plain one in another. Each parameter is therefore decided from the body that follows
    it, not from the name across the whole shader.
    """

    def parameter(match):
        prefix, texture_type, name = match.group(1), match.group(2), match.group(3)
        # Shadow comparisons are emulated with a helper (see below), so a parameter is always a plain
        # combined sampler: one function can sample the same texture both ways, and no single type
        # satisfies both.
        combined = _TEXTURE_TYPES.get(texture_type, "sampler2D")
        return "%s%s %s" % (prefix, combined, name)

    source = re.sub(
        r"([(,]\s*)(?:highp\s+|mediump\s+|lowp\s+)?(texture2D|texture3D|textureCube"
        r"|texture2DArray|textureCubeArray|itexture2D|utexture2D|itexture3D|utexture3D)\s+(\w+)",
        parameter,
        source,
    )

    # `sampler3D(tex_array[i], sampler_or_index)` -> `tex_array[i]`
    return _COMBINED_CTOR_CALL.sub(lambda match: match.group(2), source)


def merge_samplers(source):
    """Merges Vulkan's separate texture and sampler objects into combined samplers.

    Returns the rewritten source and the `texture -> sampler` pairs, which the driver needs in order to
    bind a sampler at the same slot as the texture that uses it.
    """
    source = _merge_in_functions(source)

    sampler_names = re.findall(r"uniform\s+sampler\s+(\w+)", source)
    pairs = {}
    combined_types = {}

    def collapse(match):
        combined, texture, sampler = match.group(1), match.group(2), match.group(3).strip()
        base = texture.split("[")[0].strip()
        if sampler in sampler_names:
            pairs[base] = sampler
        combined_types[base] = combined
        return texture

    # Shadow samplers have no OpenGL equivalent here; the comparison is emulated on the plain sampler.
    shadow_ctor = r"(?:i|u)?sampler\w*Shadow\s*\(\s*(.+?)\s*,\s*[^(),]+?\s*\)"
    shadow_used = [False]

    def shadow_proj(match):
        shadow_used[0] = True
        return "deko3d_shadow_proj(%s, %s)" % (match.group(1), match.group(2))

    def shadow_2d(match):
        shadow_used[0] = True
        return "deko3d_shadow_2d(%s, %s)" % (match.group(1), match.group(2))

    source = re.sub(r"textureProj\s*\(\s*" + shadow_ctor + r"\s*,\s*(.+?)\)", shadow_proj, source)
    source = re.sub(r"texture(?:Lod)?\s*\(\s*" + shadow_ctor + r"\s*,\s*(.+?)(?:,\s*[^,()]+)?\)", shadow_2d, source)

    source = _COMBINED_CTOR_CALL.sub(collapse, source)

    def replace_declaration(match):
        texture_type, name, suffix = match.group(1), match.group(2), match.group(3) or ""
        # The same texture is often declared with different types under different `#ifdef` branches
        # (`texture2DArray` for radiance octmaps, `texture2D` otherwise), so each declaration keeps its own
        # dimensionality. Only shadow-ness has to come from the use site.
        combined = _TEXTURE_TYPES.get(texture_type)
        used = combined_types.get(name)
        if used is not None and used.endswith("Shadow"):
            combined = used
        if combined is None:
            combined = used
        if combined is None:
            return match.group(0)
        return "uniform %s %s%s;" % (combined, name, suffix)

    source = re.sub(
        r"uniform\s+(?:highp\s+|mediump\s+|lowp\s+)?(texture\w+)\s+(\w+)(\s*\[[^\]]*\])?\s*;",
        replace_declaration,
        source,
    )

    # Standalone sampler objects are unreferenced now that the constructors are gone.
    bare_samplers = [match.group(1) for match in _SAMPLER_DECLARATION.finditer(source)]
    without_declarations = _SAMPLER_DECLARATION.sub("", source)
    for name in bare_samplers:
        if not re.search(r"\b" + re.escape(name) + r"\b", without_declarations):
            source = _SAMPLER_DECLARATION.sub(
                lambda match, n=name: "" if match.group(1) == n else match.group(0), source
            )

    source = re.sub(r"\buniform\s+(?:highp\s+|mediump\s+|lowp\s+)?sampler\s+(\w+)(\s*\[[^\]]*\])?\s*;", r"int \g<1>\g<2>;", source)
    source = re.sub(r"([(,]\s*)sampler\s+(\w+)(\s*\[[^\]]*\])?", r"\g<1>int \g<2>\g<3>", source)

    if shadow_used[0]:
        helpers = """
float deko3d_shadow_proj(sampler2D tex, vec4 coord) {
	return step(coord.z / coord.w, texture(tex, coord.xy / coord.w).r);
}
vec4 deko3d_shadow_2d(sampler2D tex, vec3 coord) {
	return vec4(step(coord.z, texture(tex, coord.xy).r));
}
"""
        # Inserted after the `#version` line so the directive stays first.
        version_end = source.find("\n", source.find("#version"))
        source = source[: version_end + 1] + helpers + source[version_end + 1 :]

    return source, pairs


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
    # Multiview is never used on a single-screen device, but its variants still have to bake to fill their
    # cache slots, and the OpenGL frontend has no such builtin.
    source = source.replace("gl_ViewIndex", "0")

    # Extensions the OpenGL frontend does not know; the storage types they enable are unused here.
    source = re.sub(
        r"^[ \t]*#extension\s+GL_(?:EXT_shader_|EXT_control_flow_attributes|EXT_multiview|OVR_multiview)\w*\s*:\s*\w+[ \t]*$",
        "",
        source,
        flags=re.MULTILINE,
    )

    # The types those extensions provide. `float` vectors have the same semantics for our purposes.
    source = re.sub(r"\bhalf([234])?\b", lambda m: "float" if not m.group(1) else "vec" + m.group(1), source)
    source = re.sub(r"\bf16vec([234])\b", r"vec\g<1>", source)
    source = re.sub(r"\bi16vec([234])\b", r"ivec\g<1>", source)
    source = re.sub(r"\bu16vec([234])\b", r"uvec\g<1>", source)

    # Godot's `USE_FP16` branch redefines `float` itself and swaps in f16 matrix types, which the OpenGL
    # frontend has no notion of. Those variants get the full-precision equivalents instead.
    source = re.sub(r"#define\s+float\s+float16_t", "#define float float", source)
    source = re.sub(r"\bfloat16_t\b", "float", source)
    source = re.sub(r"\bf16mat([234])\b", r"mat\g<1>", source)

    # glslang accepts `buffer restrict readonly Foo {`, but GLSL wants the memory qualifiers before the
    # block qualifier.
    source = re.sub(
        r"\bbuffer\s+((?:(?:readonly|writeonly|coherent|volatile|restrict)\s+)+)(\w+)(\s*\{)",
        lambda m: m.group(1) + "buffer " + m.group(2) + m.group(3),
        source,
    )

    source, sampler_pairs = merge_samplers(source)

    # `[[dont_unroll]]`-style attributes come from the control flow extension stripped above.
    source = re.sub(r"\[\[[^\]]*\]\]", "", source)

    # Sampler slot indices are declared as descriptor-laid-out ints (after merging, samplers become ints
    # too). They are constants, so the declaration collapses to a plain one.
    source = re.sub(r"layout\s*\([^)]*\)\s*(int|uint)\s+(\w+)\s*;", r"const \g<1> \g<2> = 0;", source)

    slots = {key: 0 for key in SLOT_LIMITS}
    # The same (set, binding) can be declared more than once under different `#if` branches; it must
    # resolve to the same slot every time.
    assigned = {}
    binding_map = {"pairs": sampler_pairs}

    def replace_layout(match):
        qualifier = match.group(1)

        if "constant_id" in qualifier:
            # No specialization constants here; the declared default is what gets baked.
            return ""

        tail = source[match.end() : match.end() + 200]
        declaration = tail.split(";", 1)[0]

        if "push_constant" in qualifier:
            slot = PUSH_CONSTANT_SLOT
            binding_map["push_constant"] = slot
            # Push constants are std430 in Vulkan, but a uniform block must be std140.
            others = [
                part.strip()
                for part in qualifier.split(",")
                if part.strip() and part.strip() != "push_constant" and not part.strip().startswith("std")
            ]
            others.insert(0, "std140")
            return "layout(%s)" % ", ".join(["binding = %d" % slot] + others)

        set_match = _SET_BINDING.search(qualifier)
        resource = _classify(declaration)
        if set_match is None or resource is None:
            return "layout(%s)" % qualifier

        binding = re.search(r"\bbinding\s*=\s*(\d+)", qualifier)
        binding_value = int(binding.group(1)) if binding else 0

        key = (resource, set_match.group(1), binding_value)
        if key not in assigned:
            if slots[resource] >= SLOT_LIMITS[resource]:
                raise RuntimeError(
                    "%s: more than %d %s bindings" % (stage, SLOT_LIMITS[resource], resource)
                )
            assigned[key] = slots[resource]
            slots[resource] += 1
        slot = assigned[key]

        binding_map["%s:%d" % (set_match.group(1), binding_value)] = slot
        if slot not in binding_map.setdefault(resource, []):
            binding_map[resource].append(slot)

        # `set` is meaningless in GLSL, `binding` becomes the flat slot. Everything else (std140/std430,
        # image formats, `readonly`/`writeonly`) is load-bearing for the OpenGL compiler.
        others = [
            part.strip()
            for part in qualifier.split(",")
            if part.strip() and not part.strip().startswith(("set", "binding"))
        ]
        return "layout(%s)" % ", ".join(["binding = %d" % slot] + others)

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


def bake_manifest(manifest_path):
    """Bakes the stages listed in a manifest produced by the export plugin."""
    import json

    with open(manifest_path) as f:
        manifest = json.load(f)

    failures = []
    for entry in manifest["stages"]:
        with open(entry["in"]) as f:
            source = f.read()
        try:
            data, _ = bake_stage(source, entry["stage"], manifest["uam"])
        except RuntimeError as error:
            # Keep the rewritten source around: the error refers to line numbers in it.
            glsl, _ = flatten(source, entry["stage"])
            with open(entry["out"] + ".glsl", "w") as f:
                f.write(glsl)
            failures.append("%s: %s" % (entry["stage"], error))
            continue
        with open(entry["out"], "wb") as f:
            f.write(data)
    return failures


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


if __name__ == "__main__":
    import sys

    if len(sys.argv) != 2:
        print("usage: dksh_bake.py <manifest.json>")
        raise SystemExit(2)

    problems = bake_manifest(sys.argv[1])
    for problem in problems:
        print(problem)
    raise SystemExit(1 if problems else 0)
