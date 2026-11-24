#!/usr/bin/env python3
"""Shader feasibility spike for the deko3d backend (PLAN.md P1.5).

Takes the shader-cache containers produced by Godot's shader baker (export a project with
`shader_baker/enabled=true` for the Vulkan driver, with a real GPU, not `--headless`), extracts every
shader stage, converts it to the GLSL dialect `uam` accepts (`spv2glsl`), and compiles it with `uam`.

Reports the pass rate and every rejection, which is the question this spike exists to answer.

usage:
    shader_spike.py <shader_baker_dir> --spv2glsl <path> --uam <path>
                    [--zstd <path>] [--work <dir>] [--filter <substring>]
"""

import argparse
import glob
import os
import shutil
import struct
import subprocess
import sys
import tempfile

CONTAINER_MAGIC = 0x43535247  # "GRSC", see RenderingShaderContainer
COMPRESSION_FLAG_ZSTD = 0x1

# RDC::ShaderStage order.
STAGE_NAMES = {
    0: "vert",
    1: "frag",
    2: "tess_ctrl",
    3: "tess_eval",
    4: "comp",
    5: "rgen",
    6: "rahit",
    7: "rchit",
    8: "rmiss",
    9: "rint",
}

HEADER_SIZE = 20  # magic, version, format, format_version, shader_count
REFLECTION_SIZE = 64  # u64 + 14 * u32
BINDING_SIZE = 28  # 7 * u32
SPECIALIZATION_SIZE = 16  # 4 * u32
SHADER_HEADER_SIZE = 16  # 4 * u32


def align(value, alignment=4):
    return (value + alignment - 1) // alignment * alignment


def parse_container(data):
    """Returns [(stage_index, compression_flags, decompressed_size, code_bytes)]."""
    magic = struct.pack("<I", CONTAINER_MAGIC)
    start = data.find(magic)
    if start < 0:
        return None

    offset = start
    _, _version, _format, _format_version, shader_count = struct.unpack_from("<5I", data, offset)
    offset += HEADER_SIZE

    fields = struct.unpack_from("<Q14I", data, offset)
    # fields[0] is the u64 vertex mask; then fragment_mask, spec_count, pipeline_type, ...
    (spec_count, set_count, stage_count, name_len) = (fields[2], fields[10], fields[13], fields[14])
    offset += REFLECTION_SIZE

    offset = align(offset + name_len)

    for _ in range(set_count):
        (uniform_count,) = struct.unpack_from("<I", data, offset)
        offset += 4 + uniform_count * BINDING_SIZE

    offset += spec_count * SPECIALIZATION_SIZE
    offset += stage_count * 4

    shaders = []
    for _ in range(shader_count):
        stage, compressed_size, flags, decompressed_size = struct.unpack_from("<4I", data, offset)
        offset += SHADER_HEADER_SIZE
        code = data[offset:offset + compressed_size]
        offset = align(offset + compressed_size)
        shaders.append((stage, flags, decompressed_size, code))
    return shaders


def find_zstd():
    for candidate in ("zstd", "zstd.exe"):
        found = shutil.which(candidate)
        if found:
            return found
    return None


def decode_code(flags, code, zstd, work, name):
    if flags & COMPRESSION_FLAG_ZSTD:
        result = subprocess.run([zstd, "-d", "-c", "-q"], input=code, capture_output=True)
        if not result.stdout:
            return None, "zstd: " + (result.stderr.decode("utf-8", "replace").strip()[:120])
        return result.stdout, None
    return code, None


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("cache_dir")
    parser.add_argument("--spv2glsl", required=True)
    parser.add_argument("--uam", required=True)
    parser.add_argument("--zstd", default=None)
    parser.add_argument("--work", default=None)
    parser.add_argument("--filter", default=None)
    args = parser.parse_args()

    zstd = args.zstd or find_zstd()
    work = args.work or tempfile.mkdtemp(prefix="deko3d_spike_")
    os.makedirs(work, exist_ok=True)

    containers = sorted(glob.glob(os.path.join(args.cache_dir, "*", "*", "*.cache")))
    if args.filter:
        containers = [c for c in containers if args.filter in c]
    if not containers:
        print(f"error: no shader containers under '{args.cache_dir}'", file=sys.stderr)
        return 2

    ok = 0
    failures = []
    broken_containers = 0
    per_family = {}

    for container in containers:
        family = os.path.basename(os.path.dirname(os.path.dirname(container)))
        shaders = parse_container(open(container, "rb").read())
        per_family.setdefault(family, [0, 0])
        if not shaders:
            broken_containers += 1
            continue

        for index, (stage, flags, _decompressed, code) in enumerate(shaders):
            stage_name = STAGE_NAMES.get(stage)
            if stage_name is None:
                per_family[family][1] += 1
                failures.append((f"{family}#{index}", f"stage {stage}", "unsupported stage"))
                continue

            name = f"{family}_{index}_{stage_name}"
            payload, error = decode_code(flags, code, zstd, work, name)
            if payload is None:
                per_family[family][1] += 1
                failures.append((name, stage_name, error))
                continue

            smolv_path = os.path.join(work, name + ".smolv")
            glsl_path = os.path.join(work, name + ".glsl")
            dksh_path = os.path.join(work, name + ".dksh")
            open(smolv_path, "wb").write(payload)

            convert = subprocess.run([args.spv2glsl, smolv_path, glsl_path], capture_output=True, text=True)
            if convert.returncode != 0 or not os.path.exists(glsl_path):
                per_family[family][1] += 1
                failures.append((name, stage_name, "spv2glsl: " + (convert.stderr or "no output").strip()[:160]))
                continue

            comp = subprocess.run([args.uam, "-s", stage_name, "-o", dksh_path, glsl_path],
                                  capture_output=True, text=True)
            if comp.returncode == 0 and os.path.exists(dksh_path):
                ok += 1
                per_family[family][0] += 1
            else:
                text = (comp.stderr or comp.stdout or "").strip().splitlines()
                per_family[family][1] += 1
                failures.append((name, stage_name, " | ".join(text[:2])[:200]))

    total = ok + len(failures)
    print("\n=== deko3d shader spike ===")
    print(f"containers: {len(containers)} (unparsed: {broken_containers})  shaders: {total}  "
          f"uam ok: {ok}  failed: {len(failures)}")
    if total:
        print(f"pass rate: {100.0 * ok / total:.1f}%")

    if failures:
        print("\n--- failures ---")
        for name, stage, message in failures[:60]:
            print(f"{name} [{stage}]: {message}")
        if len(failures) > 60:
            print(f"... and {len(failures) - 60} more")

    print("\n--- per shader family (ok/failed) ---")
    for family in sorted(per_family):
        good, bad = per_family[family]
        print(f"{family:40s} {good:3d}/{bad:<3d}")

    print(f"\nwork dir: {work}")
    return 0 if not failures else 1


if __name__ == "__main__":
    sys.exit(main())
