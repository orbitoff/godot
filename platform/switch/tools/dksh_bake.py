#!/usr/bin/env python3
"""Bakes Godot's Vulkan-flavoured GLSL into deko3d shaders (DKSH) with `uam`.

This is the host side of the bake chain (PLAN.md §3): run at export time, never on the console.

Godot's RenderingDevice shaders are Vulkan GLSL, but `uam` drives the NVIDIA OpenGL
compiler and rejects Vulkan-only syntax. Rewrites applied before compiling:

  * `layout(set = S, binding = B)` -> `layout(binding = <flat slot>)`
    Each resource class gets its own slot space, matching `Deko3DCommon`:
        uniform buffers   0..13
        storage buffers   0..15
        textures          0..31
        images            0..7
  * `layout(push_constant)` blocks become a uniform buffer in the reserved slot (14).
  * `layout(constant_id = N)` spec constants become reads of a uniform block at slot 15 that the
    driver fills per pipeline; constants the pipeline does not set keep their declared default.
  * Vulkan's separate `uniform texture2D` + `uniform sampler` pairs are merged into combined samplers.
  * 16-bit types and extensions, `buffer` qualifier order, GLSL 460 builtins.

The slot assignment and texture/sampler pairing are returned so the driver binds resources to the same
slots the baked shader expects.
"""

import json
import os
import re
import subprocess
import tempfile

STAGE_ARGS = {
    "vert": "vert",
    "frag": "frag",
    "comp": "comp",
    "tese": "tess_eval",  # codespell:ignore tese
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
# Specialization constants are read from a uniform buffer the driver fills per pipeline. The block holds
# 32 values and a mask of the ones the pipeline set, so an unset constant keeps its declared default.
SPEC_CONSTANT_SLOT = 15
SPEC_CONSTANT_COUNT = 32
SPEC_CONSTANT_BLOCK = "DekoSpecConstants"
_SPEC_CONSTANT = re.compile(
    r"layout\s*\(\s*constant_id\s*=\s*(\d+)\s*\)\s*const\s+(bool|int|uint|float)\s+(\w+)\s*=\s*([^;]+);"
)


def rewrite_spec_constants(source):
    """Turns `layout(constant_id = N) const T name = default;` into reads of the spec-constant block."""
    declared = False

    def replace(match):
        nonlocal declared
        constant_id = int(match.group(1))
        type_name, name, default = match.group(2), match.group(3), match.group(4).strip()
        if constant_id >= SPEC_CONSTANT_COUNT:
            raise RuntimeError(
                f"specialization constant {constant_id} of '{name}' exceeds the {SPEC_CONSTANT_COUNT} the driver supports"
            )
        word = f"_deko_sc.values[{constant_id >> 2}][{constant_id & 3}]"
        if type_name == "bool":
            value = f"({word} != 0u)"
        elif type_name == "int":
            value = f"int({word})"
        elif type_name == "uint":
            value = word
        else:
            value = f"uintBitsToFloat({word})"
        is_set = f"((_deko_sc.mask & {1 << constant_id}u) != 0u)"
        text = f"\n#define {name} ({is_set} ? {value} : {type_name}({default}))\n"
        if not declared:
            declared = True
            text = (
                f"\nlayout(binding = {SPEC_CONSTANT_SLOT}, std140) uniform {SPEC_CONSTANT_BLOCK} {{\n"
                f"\tuvec4 values[{SPEC_CONSTANT_COUNT // 4}];\n\tuint mask;\n}} _deko_sc;" + text
            )
        return text

    return _SPEC_CONSTANT.sub(replace, source)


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
_COMBINED_CTOR_CALL = re.compile(r"((?:i|u)?sampler(?!\w*Shadow)\w*)\s*\(\s*(.+?)\s*,\s*([^(),]+?)\s*\)")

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
        return f"{prefix}{combined} {name}"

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
    sampler_names = re.findall(r"uniform\s+sampler\s+(\w+)", source)
    pairs = {}

    # `merge` below drops the sampler argument when it rewrites the constructors, so the pairs have to be
    # recorded from the original source.
    for match in _COMBINED_CTOR_CALL.finditer(source):
        texture = match.group(2).split("[")[0].strip()
        sampler = match.group(3).strip()
        if sampler in sampler_names:
            pairs[texture] = sampler

    source = _merge_in_functions(source)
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
        return f"deko3d_shadow_proj({match.group(1)}, {match.group(2)})"

    def shadow_2d(match):
        shadow_used[0] = True
        return f"deko3d_shadow_2d({match.group(1)}, {match.group(2)})"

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
        return f"uniform {combined} {name}{suffix};"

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

    source = re.sub(
        r"\buniform\s+(?:highp\s+|mediump\s+|lowp\s+)?sampler\s+(\w+)(\s*\[[^\]]*\])?\s*;", r"int \g<1>\g<2>;", source
    )
    source = re.sub(r"([(,]\s*)sampler\s+(\w+)(\s*\[[^\]]*\])?", r"\g<1>int \g<2>\g<3>", source)

    if shadow_used[0]:
        # Godot's only comparison samplers are its shadow samplers, all `COMPARE_OP_GREATER` (reversed Z):
        # a sample passes, i.e. is lit, when the reference depth is greater than the stored one.
        helpers = """
float deko3d_shadow_proj(sampler2D tex, vec4 coord) {
	return float(coord.z / coord.w > texture(tex, coord.xy / coord.w).r);
}
vec4 deko3d_shadow_2d(sampler2D tex, vec3 coord) {
	return vec4(float(coord.z > texture(tex, coord.xy).r));
}
"""
        # Inserted after the `#version` line so the directive stays first.
        version_end = source.find("\n", source.find("#version"))
        source = source[: version_end + 1] + helpers + source[version_end + 1 :]

    return source, pairs


def _classify(declaration, type_macros=None):
    """Classifies the resource declared after a layout qualifier."""
    # A type spelled through a macro (`uniform SAMPLER_FORMAT source_color;`) is classified by what the
    # macro expands to; otherwise a texture would be taken for a uniform block and share a slot.
    if type_macros:
        for token in re.findall(r"\b[A-Z_][A-Z0-9_]*\b", declaration):
            if token in type_macros:
                declaration = declaration + " " + " ".join(type_macros[token])
    if "sampler" in declaration or "texture" in declaration or "subpassInput" in declaration:
        return "texture"
    if re.search(r"\bimage\w*\b", declaration):
        return "image"
    if re.search(r"\bbuffer\b", declaration):
        return "ssbo"
    if "uniform" in declaration:
        return "ubo"
    return None


# Read-only storage blocks the scene shaders index per light/probe/decal. Godot refills them every frame
# with only the culled, visible entries, so the first 64 KiB (a uniform buffer's limit) is always enough.
# The compiler turns storage-buffer reads into uncached global loads (hundreds of cycles each), while
# uniform buffers go through the constant cache.
PROMOTED_BLOCKS = ("OmniLights", "SpotLights", "AreaLights", "ReflectionProbeData", "Decals")
UNIFORM_BLOCK_MAX_SIZE = 65536
PROMOTED_SLOT_FLAG = 0x10000
_SCALAR_TYPES = {"float": 4, "int": 4, "uint": 4, "bool": 4}
_VECTOR = re.compile(r"^(b|i|u)?vec([234])$")
_MATRIX = re.compile(r"^mat([234])(?:x([234]))?$")
_STRUCT = re.compile(r"\bstruct\s+(\w+)\s*\{([^{}]*)\}\s*;")
_PROMOTE = re.compile(
    r"layout\s*\(([^)]*)\)\s*((?:(?:restrict|readonly|coherent|volatile)\s+)*)buffer\s+(\w+)\s*\{([^{}]*)\}\s*(\w+)\s*;"
)
_PADDING = re.compile(r"\b(float|int|uint)\s+(pad\w*)\s*\[\s*([234])\s*\]")


def _round(value, align):
    return (value + align - 1) // align * align


def _members(body):
    """Parses `type name;` / `type name[N];` / `type name[];` declarations, or None if a size is not literal."""
    members = []
    for statement in body.split(";"):
        statement = re.sub(r"//[^\n]*", "", statement)
        words = [
            w for w in statement.split() if w not in ("highp", "mediump", "lowp", "precise", "restrict", "readonly")
        ]
        if len(words) < 2:
            continue
        type_name, declarator = words[0], "".join(words[1:])
        array = None
        if "[" in declarator:
            name, rest = declarator.split("[", 1)
            size = rest.split("]", 1)[0].strip()
            if size == "":
                array = 0
            elif size.isdigit():
                array = int(size)
            else:
                return None
        else:
            name = declarator
        members.append((type_name, name, array))
    return members


def _layout(type_name, structs, rule):
    """(size, align, leaves) of one value, leaves being the (offset, bytes) of every scalar in it."""
    if type_name in _SCALAR_TYPES:
        return 4, 4, [(0, 4)]
    vector = _VECTOR.match(type_name)
    if vector:
        n = int(vector.group(2))
        return 4 * n, {2: 8, 3: 16, 4: 16}[n], [(4 * i, 4) for i in range(n)]
    matrix = _MATRIX.match(type_name)
    if matrix:
        columns = int(matrix.group(1))
        rows = int(matrix.group(2) or matrix.group(1))
        column_align = {2: 8, 3: 16, 4: 16}[rows]
        if rule == "std140":
            column_align = max(column_align, 16)
        leaves = [(c * column_align + 4 * r, 4) for c in range(columns) for r in range(rows)]
        return column_align * columns, column_align, leaves
    if type_name in structs:
        offset, align, leaves = 0, 4, []
        for member_type, _, array in structs[type_name]:
            size, member_align, member_leaves = _member_layout(member_type, array, structs, rule)
            offset = _round(offset, member_align)
            leaves += [(offset + o, b) for o, b in member_leaves]
            offset += size
            align = max(align, member_align)
        if rule == "std140":
            align = _round(align, 16)
        return _round(offset, align), align, leaves
    raise KeyError(type_name)


def _member_layout(type_name, array, structs, rule):
    size, align, leaves = _layout(type_name, structs, rule)
    if array is None:
        return size, align, leaves
    if rule == "std140":
        align = _round(align, 16)
    stride = _round(size, align)
    count = max(array, 1)
    return stride * count, align, [(i * stride + o, b) for i in range(count) for o, b in leaves]


def _padding_as_vectors(members):
    """`float pad[2]` -> `vec2 pad`: arrays only ever used as padding, which std140 would stride by 16 bytes."""
    out = []
    for type_name, name, array in members:
        if name.startswith("pad") and type_name in ("float", "int", "uint") and array in (2, 3, 4):
            prefix = {"float": "", "int": "i", "uint": "u"}[type_name]
            out.append((f"{prefix}vec{array}", name, None))
        else:
            out.append((type_name, name, array))
    return out


def promote_readonly_buffers(source, stage):
    """Turns the PROMOTED_BLOCKS into uniform blocks wherever std140 lays them out exactly as std430 did.

    Returns the source and the `(set token, binding)` of each promoted block, so the driver binds those with
    the uniform-buffer call. A struct whose padding arrays have to become vectors is rewritten as well, which
    is only done when that changes neither layout.
    """
    if stage == "comp":
        return source, set()  # Compute has six native uniform-buffer slots; not worth spending them here.
    structs = {}
    for match in _STRUCT.finditer(source):
        members = _members(match.group(2))
        if members is not None and match.group(1) not in structs:
            structs[match.group(1)] = members
    candidate = {name: _padding_as_vectors(fields) for name, fields in structs.items()}

    promoted = set()
    rewritten_structs = set()

    def try_promote(match):
        qualifier, memory, block, body, instance = match.groups()
        if block not in PROMOTED_BLOCKS or "readonly" not in memory or _SET_BINDING.search(qualifier) is None:
            return match.group(0)
        members = _members(body)
        if not members or len(members) != 1 or members[0][2] != 0:
            return match.group(0)
        element_type, element_name, _ = members[0]
        try:
            std430 = _member_layout(element_type, 1, structs, "std430")
            same430 = _member_layout(element_type, 1, candidate, "std430")
            std140 = _member_layout(element_type, 1, candidate, "std140")
        except KeyError:
            return match.group(0)
        if not (std430 == same430 == std140):
            return match.group(0)
        if element_type in structs and candidate[element_type] != structs[element_type]:
            rewritten_structs.add(element_type)
        set_token = _SET_BINDING.search(qualifier).group(1)
        binding = re.search(r"\bbinding\s*=\s*(\d+)", qualifier)
        promoted.add((set_token, int(binding.group(1)) if binding else 0))
        new_qualifier = re.sub(r"\bstd430\b", "std140", qualifier)
        if "std140" not in new_qualifier:
            new_qualifier += ", std140"
        count = max(1, UNIFORM_BLOCK_MAX_SIZE // std430[0])
        return f"layout({new_qualifier}) uniform {block} {{\n\t{element_type} {element_name}[{count}];\n}} {instance};"

    source = _PROMOTE.sub(try_promote, source)

    def rewrite_struct(match):
        if match.group(1) not in rewritten_structs:
            return match.group(0)
        body = _PADDING.sub(
            lambda m: "{}vec{} {}".format({"float": "", "int": "i", "uint": "u"}[m.group(1)], m.group(3), m.group(2)),
            match.group(2),
        )
        return f"struct {match.group(1)} {{{body}}};"

    source = _STRUCT.sub(rewrite_struct, source)
    return source, promoted


_MAIN_DECLARATION = re.compile(r"\bvoid\s+main\s*\(\s*(?:void)?\s*\)")


def flip_vertex_y(source):
    """Makes a vertex shader produce Vulkan's clip-space Y.

    Godot's shaders and matrices assume Vulkan, where clip-space Y = -1 is the top row. deko3d with an
    upper-left origin maps +Y to the top instead, so every render target would come out upside down:
    each pass inverting the previous one, mirrored triangles culled as back faces, and shadow maps
    sampled the other way up. Negating Y once, after the shader's own `main` (which may return early),
    restores Vulkan's mapping, winding included.
    """
    if _MAIN_DECLARATION.search(source) is None:
        return source
    source = _MAIN_DECLARATION.sub("void _deko_main()", source, count=1)
    return source + "\nvoid main() {\n\t_deko_main();\n\tgl_Position.y = -gl_Position.y;\n}\n"


def _array_size(declaration, defines):
    """Element count of `type name[N]` (N a literal or a #define), 1 for a plain or unsized declaration."""
    match = re.search(r"\[\s*(\w+)\s*\]\s*$", declaration.strip())
    if match is None:
        return 1
    token = match.group(1)
    if token.isdigit():
        return max(int(token), 1)
    return max(defines.get(token, 1), 1)


def flatten(source, stage):
    """Rewrites Vulkan GLSL into the flat-binding GLSL that `uam` accepts."""
    source = re.sub(r"#version\s+450", "#version 460", source)
    source = rewrite_spec_constants(source)
    if stage == "vert":
        source = flip_vertex_y(source)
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

    # Standalone sampler objects disappear during merging, so their bindings are recorded first: a
    # texture that uses one needs a sampler at its own slot.
    sampler_declarations = {}
    for match in re.finditer(r"layout\s*\(([^)]*)\)\s*(?:uniform\s+)?sampler\s+(\w+)", source):
        set_match = _SET_BINDING.search(match.group(1))
        binding = re.search(r"\bbinding\s*=\s*(\d+)", match.group(1))
        if binding:
            sampler_declarations[match.group(2)] = (set_match.group(1) if set_match else "0", int(binding.group(1)))

    source, sampler_pairs = merge_samplers(source)

    # `[[dont_unroll]]`-style attributes come from the control flow extension stripped above.
    source = re.sub(r"\[\[[^\]]*\]\]", "", source)

    # Sampler slot indices are declared as descriptor-laid-out ints (after merging, samplers become ints
    # too). They are constants, so the declaration collapses to a plain one.
    source = re.sub(r"layout\s*\([^)]*\)\s*(int|uint)\s+(\w+)\s*;", r"const \g<1> \g<2> = 0;", source)

    # `set=` is often a macro (`MATERIAL_UNIFORM_SET`); the values come from the source's own defines.
    set_defines = {
        m.group(1): int(m.group(2)) for m in re.finditer(r"#define\s+(\w+)\s+(\d+)\s*$", source, flags=re.MULTILINE)
    }

    def resolve_set(token):
        if token.isdigit():
            return int(token)
        if token in set_defines:
            return set_defines[token]
        raise RuntimeError(f"{stage}: cannot resolve uniform set '{token}' to an index")

    _push_blocks = []
    slots = {key: 0 for key in SLOT_LIMITS}
    # The same (set, binding) can be declared more than once under different `#if` branches; it must
    # resolve to the same slot every time.
    assigned = {}
    # Declared name -> (set, binding), used to resolve which sampler belongs at which texture slot.
    declared = {}
    binding_map = {"pairs": sampler_pairs}
    # Push-constant blocks keep their std430 packing, which a uniform block cannot express, so they become
    # read-only storage blocks at a fixed slot. Done before the general rewrite so the `uniform` keyword is
    # consumed with the layout.
    binding_map["push_constant"] = PUSH_CONSTANT_SLOT
    source = re.sub(
        r"layout\s*\(\s*push_constant[^)]*\)\s*uniform\s+",
        f"layout(binding = {PUSH_CONSTANT_SLOT}, std430) readonly buffer ",
        source,
    )

    source, promoted_buffers = promote_readonly_buffers(source, stage)

    type_macros = {}
    for macro in re.finditer(r"^[ 	]*#define[ 	]+(\w+)[ 	]+(\w+)[ 	]*$", source, flags=re.MULTILINE):
        type_macros.setdefault(macro.group(1), []).append(macro.group(2))

    def replace_layout(match):
        qualifier = match.group(1)

        if "constant_id" in qualifier:
            # No specialization constants here; the declared default is what gets baked.
            return ""

        tail = source[match.end() : match.end() + 200]
        declaration = tail.split(";", 1)[0]

        if SPEC_CONSTANT_BLOCK in declaration:
            # The driver's own block: its slot is fixed, not taken from a descriptor set.
            return f"layout({qualifier})"

        if "std430" in qualifier and "buffer" in declaration and _SET_BINDING.search(qualifier) is None:
            # Already a std430 storage block (a converted push-constant block): leave its binding.
            return f"layout({qualifier})"

        set_match = _SET_BINDING.search(qualifier)
        resource = _classify(declaration, type_macros)
        binding = re.search(r"\bbinding\s*=\s*(\d+)", qualifier)
        # Blit and a few internal shaders declare a binding without a set, which means set 0.
        set_token = set_match.group(1) if set_match else ("0" if binding else None)
        if set_token is None or resource is None:
            return f"layout({qualifier})"

        binding_value = int(binding.group(1)) if binding else 0

        set_index = resolve_set(set_token)
        key = (resource, set_index, binding_value)
        if key not in assigned:
            # GLSL gives an array binding N the units N..N+size-1 (`texture3D sdf_vec_textures[MAX_3D_TEXTURES]` in
            # particles): reserve them all, or the next declaration lands on the array's later elements.
            count = _array_size(declaration, defines) if resource in ("texture", "image") else 1
            if slots[resource] + count > SLOT_LIMITS[resource]:
                raise RuntimeError(f"{stage}: more than {SLOT_LIMITS[resource]} {resource} bindings")
            assigned[key] = slots[resource]
            slots[resource] += count
        slot = assigned[key]

        # The declared name is the last identifier, before any array suffix.
        words = declaration.split("[")[0].split()
        if words and words[-1].isidentifier():
            declared[words[-1]] = (set_index, binding_value)

        flag = 0
        if resource == "ubo" and any(resolve_set(t) == set_index and b == binding_value for t, b in promoted_buffers):
            # A storage buffer promoted to a uniform block: the driver binds it with the uniform-buffer call.
            flag = PROMOTED_SLOT_FLAG
        binding_map[f"{set_index}:{binding_value}"] = slot | flag
        if slot not in binding_map.setdefault(resource, []):
            binding_map[resource].append(slot)

        # `set` is meaningless in GLSL, `binding` becomes the flat slot. Everything else (std140/std430,
        # image formats, `readonly`/`writeonly`) is load-bearing for the OpenGL compiler.
        others = [
            part.strip()
            for part in qualifier.split(",")
            if part.strip() and not part.strip().startswith(("set", "binding"))
        ]
        return "layout({})".format(", ".join([f"binding = {slot}"] + others))

    defines = {name: int(value) for name, value in re.findall(r"^\s*#define\s+(\w+)\s+(\d+)\s*$", source, re.M)}
    source = _LAYOUT_BINDING.sub(replace_layout, source)

    # The driver can only see bindings, so the `texture -> sampler` names are resolved to the bindings
    # they were declared with. A texture whose sampler cannot be resolved keeps no pair and is sampled
    # through whatever is bound at its own slot.
    pair_bindings = []
    for texture_name, sampler_name in sampler_pairs.items():
        texture_binding = declared.get(texture_name)
        sampler_set = sampler_declarations.get(sampler_name)
        if texture_binding is None or sampler_set is None:
            continue
        pair_bindings.append({
            "texture_set": texture_binding[0],
            "texture_binding": texture_binding[1],
            "sampler_set": resolve_set(sampler_set[0]),
            "sampler_binding": sampler_set[1],
        })
    binding_map["pairs"] = pair_bindings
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


# `uam` lowers integer division and modulo by a non-constant to floating point, and the code it generates returns
# garbage on the GPU (`particle % params.trail_size` came out as a huge value, and the particle shader then read its
# frame history at a wild address: a texture-unit page fault 3 GiB past the heap). Constant divisors are fine. The
# few Godot shaders that divide by a variable get these exact float-based helpers instead; any other shader that
# still makes `uam` print its warning is reported when baked.
INTEGER_DIVISION_HELPERS = """uint dk_udiv(uint a, uint b) {
	uint q = uint(float(a) / float(b));
	int r = int(a) - int(q * b);
	if (r < 0) {
		q -= 1u;
	} else if (r >= int(b)) {
		q += 1u;
	}
	return q;
}

uint dk_umod(uint a, uint b) {
	return a - dk_udiv(a, b) * b;
}

ivec2 dk_idiv(ivec2 a, ivec2 b) {
	ivec2 q = ivec2(vec2(a) / vec2(b));
	ivec2 r = a - q * b;
	q -= ivec2(lessThan(r, ivec2(0)));
	q += ivec2(greaterThanEqual(r, b));
	return q;
}

"""

# (find, replace) text rules per shader family, applied to every occurrence. A rule that matches nothing is reported:
# Godot changed the shader, and the division it was written for may now be unprotected.
PARTICLES_DIVISION_RULES = [
    ("particle / params.trail_size", "dk_udiv(particle, params.trail_size)"),
    ("particle % params.trail_size", "dk_umod(particle, params.trail_size)"),
]
INTEGER_DIVISION_RULES = {
    ("ParticlesShaderRD", "comp"): PARTICLES_DIVISION_RULES
    + [("particle / (params.trail_size - 1)", "dk_udiv(particle, params.trail_size - 1u)")],
    ("ParticlesCopyShaderRD", "comp"): PARTICLES_DIVISION_RULES
    + [("params.total_particles / params.trail_size", "dk_udiv(params.total_particles, params.trail_size)")],
    ("LuminanceReduceRasterShaderRD", "frag"): [
        (
            "(dest_pos + ivec2(1)) * settings.source_size / settings.dest_size",
            "dk_idiv((dest_pos + ivec2(1)) * settings.source_size, settings.dest_size)",
        ),
    ],
    ("OctmapFilterShaderRD", "comp"): [("id.y = id.x / res;", "id.y = dk_udiv(id.x, res);")],
}


def apply_integer_division_rules(glsl, shader_name, stage):
    for (family, rule_stage), rules in INTEGER_DIVISION_RULES.items():
        if rule_stage != stage or not shader_name.startswith(family + "_"):
            continue
        for find, replace in rules:
            if find not in glsl:
                print(f"Switch baker: {shader_name}: integer division rule did not match: {find!r}")
                continue
            glsl = glsl.replace(find, replace)
        if "void main() {" not in glsl:
            print(f"Switch baker: {shader_name}: no main() to put the integer division helpers before")
            return glsl
        return glsl.replace("void main() {", INTEGER_DIVISION_HELPERS + "void main() {", 1)
    return glsl


def apply_glsl_patches(glsl, shader_name, stage):
    """Debug hook: GODOT_SWITCH_GLSL_PATCH names a JSON file listing text replacements for the flattened GLSL of
    shaders whose name contains `shader` (optionally one `stage`): [{"shader": "ParticlesShaderRD", "find": "...",
    "replace": "..."}]. Used to bisect a shader that misbehaves on hardware by cutting its body short; a patch that
    does not match is reported, so a typo cannot pass for a result."""
    path = os.environ.get("GODOT_SWITCH_GLSL_PATCH")
    if not path:
        return glsl
    with open(path, encoding="utf-8") as f:
        patches = json.load(f)
    for patch in patches:
        if patch["shader"] not in shader_name or patch.get("stage", stage) != stage:
            continue
        if patch["find"] not in glsl:
            print("GLSL patch for {} ({}) did not match: {!r}".format(shader_name, stage, patch["find"][:60]))
            continue
        glsl = glsl.replace(patch["find"], patch["replace"])
    return glsl


def bake_stage(source, stage, uam_path, extra_args=(), shader_name=""):
    """Compiles one stage and returns (dksh bytes, binding map)."""
    glsl, binding_map = flatten(source, stage)
    glsl = apply_integer_division_rules(glsl, shader_name, stage)
    glsl = apply_glsl_patches(glsl, shader_name, stage)
    if os.environ.get("DKSH_DUMP_GLSL"):
        path = os.path.join(os.environ["DKSH_DUMP_GLSL"], f"flat_{stage}_{abs(hash(source)) % 100000}.glsl")
        with open(path, "w") as f:
            f.write(glsl)

    with tempfile.TemporaryDirectory() as tmp:
        glsl_path = os.path.join(tmp, "stage.glsl")
        out_path = os.path.join(tmp, "stage.dksh")
        with open(glsl_path, "w") as f:
            f.write(glsl)

        command = [uam_path, "-s", STAGE_ARGS[stage], "-o", out_path] + list(extra_args) + [glsl_path]
        result = subprocess.run(command, capture_output=True, text=True)
        if result.returncode != 0 or not os.path.exists(out_path):
            raise RuntimeError(f"uam failed for {stage}:\n{result.stdout}{result.stderr}")
        if "non-constant integer division" in result.stdout + result.stderr:
            print(
                "Switch baker: {} ({}): divides integers by a variable, which uam gets wrong on hardware; "
                "add a rule to INTEGER_DIVISION_RULES.".format(shader_name or "?", stage)
            )

        with open(out_path, "rb") as f:
            data = f.read()

    dksh_header(data)  # validates the payload the driver will receive
    if stage != "comp" and GRAPHICS_CRS_SIZE > 0:
        data = reserve_crs_stack(data)
    if stage == "comp" and COMPUTE_CRS_SIZE is not None:
        data = set_compute_crs_size(data, COMPUTE_CRS_SIZE)
    return data, binding_map


# Per-warp call/reconvergence stack (CRS) spill area for graphics stages, matching what `uam` gives compute.
# `GODOT_SWITCH_GRAPHICS_CRS_SIZE` overrides it (0 keeps `uam`'s own: none).
GRAPHICS_CRS_SIZE = int(os.environ.get("GODOT_SWITCH_GRAPHICS_CRS_SIZE", "0x800"), 0)


# Experiment: `GODOT_SWITCH_COMPUTE_CRS_SIZE` replaces the CRS area `uam` gives compute shaders (0x800).
COMPUTE_CRS_SIZE = (
    int(os.environ["GODOT_SWITCH_COMPUTE_CRS_SIZE"], 0) if os.environ.get("GODOT_SWITCH_COMPUTE_CRS_SIZE") else None
)


def set_compute_crs_size(data, size):
    """Sets a compute DKSH's CRS size (program header `comp.crs_sz`) and its per-warp scratch to match."""
    header = dksh_header(data)
    data = bytearray(data)
    program = header["programs_offset"]
    crs = int.from_bytes(data[program + 48 : program + 52], "little")
    scratch = int.from_bytes(data[program + 20 : program + 24], "little")
    data[program + 48 : program + 52] = size.to_bytes(4, "little")
    data[program + 20 : program + 24] = (scratch - crs + size).to_bytes(4, "little")
    return bytes(data)


def reserve_crs_stack(data):
    """Gives a graphics shader somewhere to spill its call/reconvergence stack.

    The hardware keeps a warp's divergence stack (one entry per nested divergent branch or loop exit) on chip
    and spills it to local memory when it overflows, but only into the area the shader header reserves. `uam`
    reserves none for graphics stages ("TODO: Proper logic"), so a shader that nests divergent branches inside
    loops deeply enough, which Godot's per-light code does for pixels at a light's edge, reads its return
    address back from nowhere and jumps to a wild address: a GPU page fault from the constant/instruction
    cache ("GCC", VA limit violation). Reserving the same 2 KiB per warp `uam` gives compute avoids it; the
    queue's per-warp scratch (64 KiB) covers it.
    """
    header = dksh_header(data)
    data = bytearray(data)
    program = header["programs_offset"]
    # NvShaderHeader: 0x30 bytes into the code section; CommonWord3 bits 0-23 are the CRS size.
    sph = header["control_size"] + 0x30
    word0 = int.from_bytes(data[sph : sph + 4], "little")
    word3 = int.from_bytes(data[sph + 12 : sph + 16], "little")
    crs = word3 & 0xFFFFFF
    if crs >= GRAPHICS_CRS_SIZE:
        return bytes(data)
    word3 = (word3 & ~0xFFFFFF) | GRAPHICS_CRS_SIZE
    word0 |= 1 << 26  # DoesLoadOrStore: the spill is a local-memory access.
    data[sph : sph + 4] = word0.to_bytes(4, "little")
    data[sph + 12 : sph + 16] = word3.to_bytes(4, "little")
    # DkshProgramHeader.per_warp_scratch_sz (sixth word) tells deko3d how much scratch the shader needs.
    scratch = int.from_bytes(data[program + 20 : program + 24], "little")
    data[program + 20 : program + 24] = (scratch + GRAPHICS_CRS_SIZE - crs).to_bytes(4, "little")
    return bytes(data)


def bake_manifest(manifest_path):
    """Bakes the stages listed in a manifest produced by the export plugin."""
    with open(manifest_path) as f:
        manifest = json.load(f)

    failures = []
    for entry in manifest["stages"]:
        with open(entry["in"]) as f:
            source = f.read()
        try:
            data, _ = bake_stage(source, entry["stage"], manifest["uam"], shader_name=os.path.basename(entry["out"]))
        except RuntimeError as error:
            # Keep the rewritten source around: the error refers to line numbers in it.
            glsl, _ = flatten(source, entry["stage"])
            with open(entry["out"] + ".glsl", "w") as f:
                f.write(glsl)
            failures.append("{}: {}".format(entry["stage"], error))
            continue
        with open(entry["out"], "wb") as f:
            f.write(data)
        _, binding_map = flatten(source, entry["stage"])
        with open(entry["out"] + ".map.json", "w") as f:
            json.dump(binding_map, f)
    return failures


def bake(shader_name, stage_sources, uam_path):
    """Compiles every stage of a shader. Returns (per-stage DKSH, binding map)."""
    stages = {}
    binding_map = {}
    for stage, source in stage_sources.items():
        if not source:
            continue
        stages[stage], stage_map = bake_stage(source, stage, uam_path, shader_name=shader_name)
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
