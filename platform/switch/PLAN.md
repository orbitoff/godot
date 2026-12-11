# deko3d / Nintendo Switch platform port — implementation plan

Target tree: this checkout (`HEAD` = `c51ff06e88`, Godot 4.8 `beta`, detached).
Host toolchain: `C:\Development\devkitPro` (devkitA64 `aarch64-none-elf-gcc 16.1.0`, `libnx` with
`libdeko3d.a` / `libdeko3dd.a`, `tools/bin/{uam,elf2nro,nacptool,build_romfs,nxlink}.exe`).
This plan adds **`platform/switch`** (OS/DisplayServer/input/audio/export) and
**`drivers/deko3d`** (a `RenderingDeviceDriver` + swapchain) and the **shader pipeline** that turns
Godot's RD shaders into deko3d `DKSH` modules.

Nothing in this plan exists in the tree yet: `platform/` has only android, ios, linuxbsd, macos,
visionos, web, windows.

---

## 0. TL;DR

| | |
|---|---|
| Goal | Godot 4.8 templates running on Horizon OS (homebrew NRO) with the **Mobile** renderer over deko3d; Forward+ after. |
| Not a goal | Editor on device, Vulkan/OpenGL on device, upstream merge (see §2). |
| Shape | `platform/switch` (new platform, own build system glue) + `drivers/deko3d` (new RD backend) + editor-side shader baker plugin (`uam` runs **on the PC at export**, no compiler on device). |
| Biggest risk | Not the driver — it is `uam` accepting the GLSL that Godot's RD shaders transpile to. Gate **P1.5** settles it on the PC before any driver work. |
| MVP | 2D/canvas + Mobile 3D in a `.nro` at 720p handheld / 1080p docked, audio, input, export from the PC editor. |
| Effort | ~26–36 dev-weeks to full parity; ~16–20 to MVP (one engineer, already fluent in Godot's RD). |

Milestones (each is a demonstrable artifact, not a code milestone):

- M1 `scons platform=switch` produces a `.nro` that boots, logs to `nxlink` **and** to
  `sdmc:/switch/godot/logs/godot.log` (nxlink cannot download files; the SD log is the fallback).
- M2 Same NRO opens a window, reads input, plays audio, and presents a deko3d **clear** at display rate.
- M3 Export from the PC editor works (NRO + PCK).
- M4 A 2D project (Control nodes, textures, fonts) renders correctly.
- M5 A 3D Mobile project renders a scene with shadows, sky and post-processing.
- M6 Forward+ boots (compute path, clustered lighting).
- M7 Dock/undock, suspend/resume, 60 fps budget met on a shipping project.

---

## 1. Verified starting point (checked on this machine, not assumed)

1. **Toolchain works and links deko3d.** A trivial `libnx` + `deko3d` program compiles and links with:
   ```
   aarch64-none-elf-gcc -march=armv8-a+crc+crypto -mtune=cortex-a57 -mtp=soft -fPIE -D__SWITCH__ \
       -I$DEVKITPRO/libnx/include -c t.c
   aarch64-none-elf-gcc -specs=$DEVKITPRO/libnx/switch.specs ... -lnx -ldeko3d
   ```
   C++20 + `-fexceptions` also compiles (relevant only if we ever build SPIRV-Cross/uam for aarch64).
2. **`uam` works and emits DKSH.** `uam.exe -s frag -o out.dksh in.glsl` on `#version 460` GLSL produced a
   valid `DKSH` blob (512 bytes). `uam` accepts `vert, tess_ctrl, tess_eval, geom, frag, comp` and *only* GLSL
   (no SPIR-V, no runtime compilation — by design, per deko3d's FAQ).
3. **deko3d in this libnx is a full API**: `DkDevice/DkQueue/DkCmdBuf/DkMemBlock/DkSwapchain/DkImage/
   DkSampler`, `dkCmdBufPushConstants`, `dkCmdBufBindUniformBuffers/StorageBuffers/Textures/Images`,
   `dkCmdBuf{Bind}Image/SamplerDescriptorSet`, `dkMakeTextureHandle`, `dkCmdBufBarrier`,
   `dkFence`, `dkCmdBufReportCounter`, 8 render targets, 32 vertex attributes, 16 vertex buffer slots.
   Formats include `Z24S8`, `ZF32_X24S8`, `RGBA8_Unorm_sRGB`, BC1–BC7 (incl. sRGB), ASTC (incl. sRGB), ETC2.
4. **`portlibs/switch` is empty** — no prebuilt zlib/libpng/freetype/etc. Everything must come from Godot's
   bundled `thirdparty/` (builtin) and modules must not require system libs.
5. **`drivers/unix` is compiled for every platform but its content is `#ifdef UNIX_ENABLED`**
   (`drivers/unix/os_unix.cpp:33`). So Switch can `#define UNIX_ENABLED` and reuse
   `OS_Unix`, `FileAccessUnix`, `DirAccessUnix`, `ThreadPosix`, `IPUnix`, `NetSocketUnix` — exactly what
   Android does (`platform/android/detect.py:303`).
6. **RD backend surface is 152 pure virtuals** (`servers/rendering/rendering_device_driver.h`); the shader
   container format is a required virtual (`get_shader_container_format()`, line 961). `DisplayServer` has 45
   pure virtuals, `OS` 28 (many already satisfied by `OS_Unix`).
7. **Export-time shader baking is a first-class extension point**: `editor/shader/shader_baker/`
   (`shader_baker_export_plugin{,_platform_vulkan,_platform_metal,_platform_d3d12}`), selected by the export
   feature `shader_baker` + the project setting `rendering/rendering_device/driver`
   (`editor/export/shader_baker/shader_baker_export_plugin.cpp:60`). Registration happens in
   `editor/editor_node.cpp:9688` behind `VULKAN_ENABLED`/`D3D12_ENABLED`/`METAL_ENABLED`; sources are added in
   `editor/shader/shader_baker/SCsub`. A `deko3d` platform plugin slots in exactly there.
8. **SPIRV-Cross already emits what `uam` needs.** `thirdparty/spirv-cross/spirv_glsl.hpp:99`
   (`vulkan_semantics = false`, the default) makes bindings plain `layout(binding = N)`, and
   `spirv_glsl.cpp:3009-3025` emits specialization constants as `#ifndef SPIRV_CROSS_CONSTANT_ID_n /
   #define … / #endif` + `const T name = MACRO;` — i.e. a **textual, deterministic** handle on both spec
   constants and bindings, at bake time. `emit_push_constant_as_uniform_buffer = true` (`:120`) turns push
   constants into a UBO, which is what deko3d can actually bind.
9. **devkitA64 ships PIC archives** under `aarch64-none-elf/lib/pic` and
   `lib/gcc/aarch64-none-elf/<ver>/pic`. They must be searched first, otherwise linking fails with
   `read-only segment has dynamic relocations`: the default `libstdc++.a` objects are non-PIC and
   place `__cxxabiv1::__class_type_info`'s vtable in `.rodata`, which `switch.specs`' `-z text`
   rejects. This is the single most important build-integration detail of the port.
10. **newlib gaps that matter** (devkitA64 GCC 16.1.0): no `<sys/mman.h>`, `<dlfcn.h>`,
   `<syslog.h>`, `<execinfo.h>`, `<termios.h>`, `<sys/un.h>`, `<ifaddrs.h>`; symbols declared but
   missing at link time: `pipe`, `fork`, `execvp`, `waitpid`, `mkfifo`, `sysconf`, `sigaction`,
   `posix_memalign`, `pthread_setname_np`, `if_indextoname`, `getrlimit`; `_POSIX_VERSION` is not
   defined. Present and working: `clock_gettime(CLOCK_MONOTONIC)`, `gettimeofday`, `nanosleep`,
   `pthreads`, POSIX semaphores, BSD sockets, `opendir/readdir`, `isatty`, `kill(getpid())`.
11. **All 32 `constant_id` sites in the RD shaders are `bool`/`uint` used in conditionals**
   (`scene_forward_mobile_inc.glsl:58-60,236`, `scene_forward_clustered_inc.glsl:64-65,162`,
   `tonemap_mobile.glsl:63-80`, `blur_raster.glsl:49-50`, `gi.glsl:17-19`, `cluster_render.glsl:74`,
   `canvas_uniforms_inc.glsl:86`). None is used as an array size or a `switch` label — this is what makes
   §4.D (spec constants → UBO) viable.

---

## 2. Scope, and the one thing to decide up front

**In scope:** Horizon OS homebrew (`.nro`), docked/handheld, one window, HID (Joy-Con/Pro/touch), audren
audio, `sdmc:` file system, PC-side export, Mobile then Forward+ renderers, 2D/canvas.

**Out of scope (v1):** editor on device (memory + no keyboard), GDExtension `dlopen`, C#/Mono, video
decoding (needs a portlib), MIDI/accessibility, Vulkan/OpenGL drivers on device, `library` builds.

**Upstream:** godotengine/godot will not accept a Switch platform (precedent: PR #88747 closed as
"reverse engineering / legal / niche"). Therefore this lives as a **fork with a self-contained
`platform/switch` + `drivers/deko3d` + a small, enumerated set of edits to shared files** (§4.F lists
every one of them). Keep the shared-file diff to a minimum so rebases stay cheap; prefer `#ifdef
DEKO3D_ENABLED` / build-option gating over behavioral changes.

---

## 3. Architecture

### A. Layering

```
main/main.cpp ──► DisplayServerSwitch ──► RenderingContextDriverDeko3D ──► RenderingDeviceDriverDeko3D
                        │                        (DkDevice, DkQueue,                 (the 152 virtuals)
                        │                         NWindow → DkSwapchain)
                        ├── OS_Switch : OS_Unix (files, threads, time, dirs, net via libnx devoptab)
                        ├── Input: libnx hid (+ touch, + swkbd)
                        └── AudioDriverSwitch (audren)
```

The RD layer is driver-only: **no changes to `servers/rendering/renderer_rd/**`** in the MVP. Everything
Godot needs that deko3d lacks is emulated inside `drivers/deko3d` (render passes, subpasses, semaphores,
query pools, layout transitions).

### B. Build-system integration (minimal, enumerated)

| File | Change |
|---|---|
| `SConstruct` | add `opts.Add(BoolVariable("deko3d", "Enable the deko3d rendering driver on supported platforms", False))` next to `vulkan`/`d3d12`/`metal` (~line 206); add `env["deko3d"] = False` in the "rendering_device disabled" block (~line 726); `env.Append(CPPDEFINES=["DEKO3D_ENABLED"])` next to `RD_ENABLED` (~line 719). |
| `drivers/SCsub` | `if env["deko3d"]: (validate "deko3d" in env["supported"]; SConscript("deko3d/SCsub"))` — same shape as the `d3d12` block at line 49. |
| `editor/shader/shader_baker/SCsub` | `if env["deko3d"]: env.add_source_files(env.editor_sources, "shader_baker_export_plugin_platform_deko3d.cpp")` |
| `editor/editor_node.cpp` | `#ifdef DEKO3D_ENABLED` block registering `ShaderBakerExportPluginPlatformDeko3D` (~line 9698). |
| `main/main.cpp` | `#ifdef DEKO3D_ENABLED available_drivers.push_back("deko3d");` inside the `forward_plus`/`mobile` block (~line 2604). |
| `platform/SCsub`, `SConstruct` platform scanning | **no change** — platforms are auto-discovered from `platform/*/detect.py` (`SConstruct:77`). |

`platform/switch/detect.py::get_flags()` returns
`{"arch": "arm64", "target": "template_release", "vulkan": False, "opengl3": False, "deko3d": True,
"rendering_device": True, "use_static_cpp": True, "supported": ["deko3d"]}` — this is how a new platform
turns off the drivers it cannot build, with no edits to `drivers/SCsub`'s existing blocks.

### C. Memory model (the thing that decides whether this is fast or dies)

deko3d gives *unified* memory: one `DkMemBlock` is both CPU- and GPU-addressable, `buffer_map()` is
`dkMemBlockGetCpuAddr()+offset`, `buffer_get_device_address()` is `dkMemBlockGetGpuAddr()+offset`. But
**each memblock consumes OS bookkeeping** (nvmap handle + GPU mapping), and Godot creates thousands of
buffers/textures. So:

- `deko3d::MemoryManager`: large `DkMemBlock` arenas (64 MiB steps, `CpuUncached|GpuCached` for data,
  `Code` blocks for shaders, `Image` blocks for images), with a suballocator (offset allocator, same idea
  as `thirdparty/offset_allocator` used by Metal). BufferID/TextureID = `{block, offset, size}`.
- Never free a `Code` block (deko3d cannot reuse code-segment mappings), reuse it — same conclusion the
  halo port reached.
- Keep `DK_SHADER_CODE_UNUSABLE_SIZE` (0x400) free at the end of code blocks and align shaders to 0x100.
- `buffer_persistent_map_advance()` / dynamic buffers: Godot's dynamic buffer path exists; map it onto
  per-frame ring slices inside one arena (no re-upload of the whole buffer).

### D. Shader pipeline (the risky part) — decided

Chain, all on the **PC at export time**:

```
RD GLSL (glslang, existing ShaderRD::compile_stages)  →  SPIR-V  →  SPIRV-Cross(vulkan_semantics=false,
emit_push_constant_as_uniform_buffer=true)  →  GLSL 460  →  binding flatten + spec-constant rewrite
→  uam.exe  →  DKSH  →  RenderingShaderContainerDeko3D  →  shader_cache in the PCK
Runtime: RenderingDeviceDriverDeko3D::shader_create_from_container() just copies DKSH into code memory
and builds a DkShader. No compiler, no hitches, no libuam on device.
```

Why not the alternative (compile on device with `libuam.a`, as the Halo/Sonic ports do): it needs uam
cross-built for aarch64 (meson + patched Mesa), adds ~5–8 MB to the NRO, and costs 85–236 ms per shader on
a real console. Keep it as an *optional* later optimization, not as the first design.

Two rewrites inside `RenderingShaderContainerDeko3D::set_code_from_spirv()`:

1. **Bindings.** deko3d has flat, per-stage slots (16 UBO, 16 SSBO, 32 combined samplers, 8 images) and
   no `set`. Build the per-stage map from the container's reflection (`ReflectionBindingData`:
   `type`, `binding`, `stages`, `texture_type`) and rewrite `layout(binding = b) uniform …` into
   `layout(binding = N)` where `N` is the dense per-stage slot. Emit the map into the container footer;
   `uniform_set_create()` inverts it.
2. **Specialization constants.** Replace, per shader:
   `#ifndef SPIRV_CROSS_CONSTANT_ID_n / #define … / #endif / const T name = MACRO;`
   with members of a generated `layout(std140, binding = 15) uniform GodotSpecConstants { … };`
   (`15` is the reserved slot, `std140`, members in `constant_id` order). The driver then writes those
   values with `dkCmdBufPushConstants()` when a pipeline is bound — RD keeps passing
   `PipelineSpecializationConstant`s to `*_pipeline_create()`, the driver stores them in the pipeline
   object and never needs a new pipeline per combination.
   Cost: those branches stop constant-folding (a real but bounded GPU cost on Maxwell).
   Fallback: if a spec constant sits in a non-substitutable position (array size, `switch` label,
   `local_size_*_id`), the baker logs it and emits N baked variants declared by a
   `switch/shader_variants` setting; if that is empty, export fails loudly rather than silently
   rendering wrong.

Additional required transforms for `uam` compatibility (documented in the uam README; verified against
Mesa 19 semantics):
- `#version 460` first line, `DEKO3D` is predefined (100), no `precision` statements.
- no loose uniforms (everything in a block) — SPIRV-Cross already does this.
- `gl_FragCoord` follows the `DkDeviceFlags` (we create the device with
  `DepthZeroToOne | OriginUpperLeft`); no `layout(origin_upper_left)`, no `pixel_center_integer`.
- integer `/` and `%` with non-constant divisors become float ops (warn at bake if found).
- 32 samplers/stage: Godot RD shaders stay well below this; assert at bake.

Bake-time tooling: `uam` is found via export option `switch/uam_path`
(default `%DEVKITPRO%/tools/bin/uam`, then `PATH`); missing ⇒ export error with instructions.
`uam` is invoked as a subprocess, one per stage per shader, in parallel across `WorkerThreadPool` (the
baker already runs on worker threads).

### E. deko3d ↔ Godot RD mapping (the driver's core table)

| Godot RD | deko3d | Notes |
|---|---|---|
| `buffer_create` / `buffer_map` | `DkMemBlock` slice; CPU addr directly (UMA) | no `vkMapMemory` equivalent needed |
| `texture_create` | `DkImageLayout` + `dkImageInitialize` | format table: `DataFormat` → `DkImageFormat` (nearly 1:1, incl. sRGB/BC/ASTC/ETC2/Z24S8) |
| `sampler_create` | `DkSampler` + `dkSamplerDescriptorInitialize` | anisotropy/LOD bias/max-lod/border supported |
| `vertex_format_create` | `DkVtxAttribState[]` / `DkVtxBufferState[]` | 32 attribs, 16 buffers |
| `render_pass_create` / `framebuffer_create` | *emulated*: store attachments + load/store ops; bind with `dkCmdBufBindRenderTargets` | subpasses become barrier-separated passes (correct, loses tile-memory benefit) |
| `render_pipeline_create` / `compute_pipeline_create` | plain state structs (`DkRasterizerState`, `DkBlendState`, `DkDepthStencilState`, `DkColorWriteState`, `DkMultisampleState`, `DkViewport`, `DkScissor`) applied at draw time | deko3d has no pipeline objects; the driver keeps pipelines as immutable state bundles |
| `uniform_set_create` | descriptor sets in a GPU-visible arena + flat UBO/SSBO slots | `dkMakeTextureHandle(imageId, samplerId)` for combined samplers |
| push constants | `dkCmdBufPushConstants()` into a per-frame uniform arena | per draw |
| `command_pipeline_barrier` / layout transitions | `dkCmdBufBarrier(DkBarrier_Fragments/DkBarrier_Full, DkInvalidateFlags_*)`; transitions are no-ops | report `API_TRAIT_TEXTURES_REQUIRE_LAYOUT_TRANSITIONS = false`, `API_TRAIT_HONORS_PIPELINE_BARRIERS = false` |
| `fence_*` / `semaphore_*` | `DkFence` for both (`dkFenceWait`, `dkCmdBufSignalFence`, `dkQueueSignalFence`) | one queue; no queue families (`command_queue_family_get` returns 1) |
| `command_buffer_*` | `DkCmdBuf` + backing memory slab; `command_buffer_begin_secondary` → `dkCmdBufCallList` | state **persists in the queue between command lists** — every pass must (re)bind everything it depends on |
| `swap_chain_*` | `DkSwapchain` on `nwindowGetDefault()`; `dkQueueAcquireImage` / `dkQueuePresentImage` | `nwindowSetDimensions` is refused while buffers are registered ⇒ destroy the old swapchain first when resizing |
| `has_feature()` | `SUPPORTS_BUFFER_DEVICE_ADDRESS=false`, `SUPPORTS_MULTIVIEW=false`, `SUPPORTS_FRAGMENT_SHADER_WITH_ONLY_SIDE_EFFECTS=false`, `SUPPORTS_IMAGE_ATOMIC_32_BIT=true`, `SUPPORTS_POINT_SIZE=false`, `SUPPORTS_GPU_MAPPABLE_BUFFER=true`, rest false | audit `limit_get()` too |

### F. Every edit to shared (non-`platform/`, non-`drivers/deko3d`) code

This is the list as it stands after P0 (§11). Everything here is a "this platform does not have that
facility" guard; nothing changes behavior on other platforms.

| File | Change |
|---|---|
| `SConstruct` | `deko3d` build option + `DEKO3D_ENABLED` + reset it when `rendering_device` is off (P2). |
| `drivers/SCsub` | `deko3d` driver block (P2). |
| `editor/shader/shader_baker/SCsub`, `editor/editor_node.cpp` | deko3d shader baker platform plugin (P5). |
| `main/main.cpp` | `DEKO3D_ENABLED` in the `forward_plus`/`mobile` driver list (P2). |
| `servers/display/display_server.cpp` | `DEKO3D_ENABLED` in `can_create_rendering_device()` (P2). |
| `modules/raycast/config.py` | `can_build()` false for switch: Embree's SSE2NEON layer does not build. |
| `modules/upnp/config.py` | `can_build()` false for switch: miniupnpc needs `if_indextoname()`. |
| `modules/websocket/SCsub` | also define `HAVE_ARPA_INET_H` on non-Windows: newlib declares `htonl()` there, not in `<netinet/in.h>` (harmless on glibc). |
| `drivers/unix/os_unix.cpp` | `SWITCH_ENABLED` guards: `<dlfcn.h>`, `_load_iconv()`, `execute*`/`create_process`/`kill`/`_wait_for_pid_completion`/`_check_pid_is_running`, `open/close_dynamic_library` + symbol lookup, `sigaction()` in `initialize_debugging()`, `getrlimit()` in `get_memory_info()`, `FileAccessUnixPipe` registration. |
| `drivers/unix/file_access_unix.cpp` | `SWITCH_ENABLED` added to the "no extended attributes" platform list and the `<sys/xattr.h>` include. |
| `drivers/unix/file_access_unix_pipe.{h,cpp}` | whole file disabled for switch (`mkfifo`/`pipe` do not exist). |
| `drivers/unix/syslog_logger.cpp` | whole file disabled for switch (no `<syslog.h>`). |
| `drivers/unix/ip_unix.cpp` | `getifaddrs()` guarded out; `get_local_interfaces()` reports nothing. |
| `drivers/unix/net_socket_unix.cpp` | `<arpa/inet.h>` for `htons()/ntohs()`, and a local `struct ipv6_mreq` (newlib has none). |
| `thirdparty/mbedtls/godot/godot_mbedtls_platform.cpp` | `mbedtls_ms_time()` implementation behind `MBEDTLS_PLATFORM_MS_TIME_ALT` (newlib has no `_POSIX_VERSION`). |
| `thirdparty/manifold/src/svd.h` | `#undef _S` (newlib `<ctype.h>` character-class macro vs. a local variable). |

Platform-local workarounds that do *not* touch shared code: `platform/switch/platform_config.h`
(`PTHREAD_NO_RENAME`), `platform/switch/sys/un.h` shim, `posix_memalign()` in `switch_glue.c`,
`JPH_PLATFORM_BSD` / `MBEDTLS_*` defines and `builtin_pcre2_with_jit=no` in `detect.py`.

Anything else is a red flag during review: fix it in the platform instead.

---

## 4. Target file layout

```
platform/switch/
  detect.py                     can_build() (checks $DEVKITPRO), get_opts(), get_flags(), configure()
  README.md                     build + legal notes
  SCsub                         sources, include paths, link (switch.specs, -lnx -ldeko3d), elf2nro post-action
  platform_switch_builders.py   elf2nro / nacptool / build_romfs wrappers
  os_switch.{h,cpp}             OS_Switch : OS_Unix  (init applet/socket/hid, cores, ticks, temp/data dirs)
  display_server_switch.{h,cpp} single-window DisplayServer; applet loop; dock/undock; vsync pacing
  godot_switch.cpp              main(), crash handler hooks, applet boot (full-memory check)
  input_switch.{h,cpp}          hid: pad (both joy-cons merged), touch, motion, swkbd
  audio_driver_switch.{h,cpp}   audren: 48 kHz stereo, ring buffer + mix thread
  api/api.{h,cpp}               platform-exclusive API (SwitchPad/touch) for GDScript  [optional, P8]
  doc_classes/EditorExportPlatformSwitch.xml
  export/export_plugin.{h,cpp}  EditorExportPlatformSwitch (NRO + PCK, fused romfs, icon/nacp, presets)
  export/export.cpp             register_exporters()
drivers/deko3d/
  SCsub                         driver sources (+ editor-only thirdparty: spirv-cross)
  rendering_context_driver_deko3d.{h,cpp}   DkDevice + NWindow → surfaces, driver_create()
  rendering_device_driver_deko3d.{h,cpp}    the 152 virtuals
  rendering_shader_container_deko3d.{h,cpp} container format; set_code_from_spirv() → DKSH via SPIRV-Cross + uam
  mem_allocator_deko3d.{h,cpp}              arena/suballocator (§3.C)
  pipeline_deko3d.{h,cpp}                   state bundles, uniform-set → binding maps, push-constant UBO
  formats_deko3d.h                          DataFormat ↔ DkImageFormat, VertexFormat ↔ DkVtxAttribState
  godot_deko3d.h                            thin C++ helpers over deko3d C API
editor/shader/shader_baker/
  shader_baker_export_plugin_platform_deko3d.{h,cpp}   (new, ~120 lines, mirrors the d3d12/metal ones)
```

---

## 5. Phases

Each phase ends with a **gate** that is a demonstration, not a code review. Do not start the next phase
if the gate fails; the plan's order is deliberate (cheapest unknowns first).

### P0 — Build scaffold, boots and logs (≈1 week)

1. `platform/switch/detect.py`: `can_build()` = `$DEVKITPRO` present and `libnx/include/switch.h` exists;
   default `DEVKITPRO` to `C:\Development\devkitPro` on Windows. `configure(env)` sets
   `CC/CXX/LINK/AR = aarch64-none-elf-*`, `env["arch"]="arm64"`, and the flags
   `-march=armv8-a+crc+crypto -mtune=cortex-a57 -mtp=soft -fPIE -D__SWITCH__`,
   `CPPDEFINES += ["SWITCH_ENABLED","UNIX_ENABLED"]`, `CPPPATH += [$DEVKITPRO/libnx/include]`,
   `LINKFLAGS += [-specs=$DEVKITPRO/libnx/switch.specs]`, `LIBPATH += [libnx/lib]`, `LIBS += [nx]`,
   `env["PROGSUFFIX"] = ""`, `env["SHLIBSUFFIX"] = ".a"`.
2. `platform/switch/SCsub`: build all platform sources with `env.add_program("#bin/godot", …)`; add a
   post-action that runs `elf2nro` with the icon/`nacp` produced by `nacptool`
   (`platform_switch_builders.py`), so `bin/godot.switch.template_debug.arm64.nro` appears.
3. `os_switch`: `OS_Unix` subclass; `initialize_core()` calls `appletGetAppletType` (refuse applet mode:
   "run in full-memory mode"), `socketInitialize`, `nifmInitialize`, `fsInitialize` is implicit
   (`sdmc:` is a libnx devoptab), `set_cwd("sdmc:/")`; `get_data_path()` → `sdmc:/switch/godot/…`;
   `get_ticks_usec()` on `armGetSystemTick`; `get_processor_count()` = 3;
   `delay_usec` → `svcSleepThread`.
4. `godot_switch.cpp`: `main()` (as `platform/linuxbsd/godot_linuxbsd.cpp` does), stdout redirected to a
   socket for `nxlink -s`.

**Gate:** `scons platform=switch target=template_debug` produces a `.nro`; `nxlink -s` shows Godot's boot
log and it exits cleanly at the "no display server" path — with `--rendering-driver dummy`, `--headless`
runs `Main::iteration()` for N frames.

### P1 — OS layer (files, dirs, threads, time, net) (≈2 weeks)

`UNIX_ENABLED` gives us `FileAccessUnix`/`DirAccessUnix`/`ThreadPosix`/`IPUnix`/`NetSocketUnix`.
What must be verified/patched, in order:

1. **`sdmc:` I/O** — open/read/write/`ftruncate`/`fsync`/`readdir` on the libnx `fsdev` devoptab. Spike:
   mount, create 200 files, list, delete, and `DirAccess::get_files()` (if `getdents` is missing on the
   firmware, `DirAccessUnix` needs a fallback via `fsdev` enumeration — this is the #1 gotcha, found the
   hard way by other Switch ports).
2. `OS_Unix` overrides: `get_user_data_dir` (sdmc), `get_executable_path` (`argv[0]` or
   `romfs:/godot.nro`), `get_temp_path`, `execute`/`create_process`/`kill` (return `ERR_UNAVAILABLE`),
   `open_dynamic_library` (disable GDExtension), `get_environment`/`set_environment` (a fake env table),
   `get_locale` (via `setInitialize`/`setsysGetLanguage`), `get_datetime` (via `time()`; RTC from libnx),
   `alert` (`appletCreateLibraryApplet`/fatal), `set_thread_name`, `get_memory_info`, `get_unix_time`.
3. **Thread affinity**: `ThreadPosix` works via newlib pthreads; `OS_Switch` pins the main thread to core 0
   (`svcSetThreadCoreMask`) and exposes the other two for the worker pool (`get_default_thread_pool_size()`).
4. `#ifdef SWITCH_ENABLED` guards in `drivers/unix/os_unix.cpp` where Horizon lacks the syscall (fork/exec,
   `dlfcn`, `syslog`).
5. Modules: verify `modules/*` build without portlibs (builtin libs only); disable what cannot (e.g.
   `upnp`, `webp`/`vorbis` can stay builtin, `speech`, `regex` fine). Add a `platform/switch/` module skip
   list if needed.

**Gate:** a test scene that writes/reads files, lists dirs, spawns WorkerThreadPool tasks, and reads
`Time.get_unix_time_from_system()` — all correct, and `OS.get_user_data_dir()` persists across boots.

### P1.5 — Shader feasibility spike (PC only, ≈1 week) ← **do this before the driver**

No Switch code. Take 8–12 representative RD shaders (`canvas.glsl`, `scene_forward_mobile.glsl`,
`sky.glsl`, `ssao.glsl` (compute), `tonemap_mobile.glsl`, `blur_raster.glsl`, `canvas_sdf.glsl`
(compute, image stores), `scene_forward_clustered.glsl`), compile them to SPIR-V with the editor's
glslang path (`--generate-spirv-debug-info` or a tiny `--dump-spirv` tool), then run the §3.D chain on
the PC and compile each result with `uam.exe`. Also verify the produced DKSH loads on hardware (a 30-line
`DkShader` init), and measure `uam` time per shader.

**Gate:** ≥90 % of the corpus compiles with `uam`; every failure has a named, bounded cause (a specific
GLSL construct we can rewrite in the container, or a `#ifdef` we can add to a core shader). If instead the
failures are diffuse, stop and re-plan: the fallback is the proven `switch-mesa`/NVK route
(existing third-party port) and this plan is archived.

### P2 — deko3d context, swapchain, device, clear (≈2 weeks)

1. `RenderingContextDriverDeko3D`: `DkDevice` (`DepthZeroToOne | OriginUpperLeft`), one `DkQueue`
   (graphics+compute, high priority), `surface_create(NWindow*)`, `surface_set_size` (destroy + recreate
   the swapchain), vsync mode (from `appletGetOperationMode`), `driver_create()`.
2. `RenderingDeviceDriverDeko3D` skeleton implementing the *plumbing* virtuals only: device init,
   `command_queue_*`, `fence_*`, `semaphore_*`, `command_pool_*`, `command_buffer_*` (with a command
   memory ring + `cbAddMem` growth so a big frame never aborts), `swap_chain_*`, `limit_get`,
   `has_feature`, `api_trait_get`, `get_capabilities` (`DEVICE_UNKNOWN`, "deko3d/Maxwell").
3. `DisplayServerSwitch` minimal: create surface from `nwindowGetDefault()`, `process_events()` driving
   `appletMainLoop()`, `screen_get_size()` from `appletGetOperationMode` (1280×720 handheld / 1920×1080
   docked), `window_get_*` stubs, `swap_buffers()` presenting via the RD draw path.
4. `--rendering-method mobile` boots `RendererSceneRenderRD` until it needs a real pipeline; a hard-coded
   clear of the backbuffer proves presentation.

**Gate:** On hardware: an NRO that presents a colored clear at display rate, dock/undock switches
resolution without a crash, `dkQueueIsInErrorState` never trips, and the frame loop survives 10 minutes.

### P3 — Export plugin (≈2 weeks, parallel with P2)

`EditorExportPlatformSwitch`: template export (`ExportTemplate` files by arch/target), `.nro` from the
template + `.pck` appended via Godot's standard PCK marker, *or* fused into `romfs:` with `build_romfs`
(export option `switch/packaging` = `separate` | `fused`); icon (`.jpg`) + `nacp` metadata from preset
options (title/author/version); `shader_baker` feature always pushed (mandatory — no runtime compiler),
`rendering/rendering_device/driver=deko3d` enforced in the preset's project settings; `switch/uam_path`
option; validation errors instead of silent misconfiguration.

**Gate:** from a clean PC editor, "Export → Switch" yields a `.nro` (and `.pck`), which runs on hardware
and finds its data.

### P4 — RD resources and the draw path (≈7 weeks)

Ordered so each step is visually verifiable, and split into independently mergeable commits:

1. **Buffers** (`MemoryManager` arenas, UMA mapping, dynamic ring).
2. **Textures** (`DkImageLayout`, format table, views/slices/mips/arrays/cubes/3D, `texture_get_data` via a
   copy to a CPU-readable arena, `texture_update` via `dkCmdBufCopyBufferToImage`), samplers.
3. **Render passes / framebuffers** (emulation + load/store ops via `dkCmdBufClearColor`/
   `dkCmdBufClearDepthStencil`/`dkCmdBufDiscardColor`), **barriers**, `swap_chain_get_render_pass`.
4. **Uniform sets** (descriptor arena, `DkResHandle` combined handles, flat UBO/SSBO slot mapping from the
   shader container's map), **push constants**.
5. **Pipelines + draws** (`dkCmdBufBind*State`, `dkCmdBufSetViewports/Scissors`, `dkCmdBufDrawIndexed`),
   indirect draws, index formats, primitive restart, depth bias, blend/color-write, multisample resolve
   (`dkCmdBufResolveImage`), `texture_copy`/`texture_resolve`/`texture_blit`, `fill_buffer`/`clear_buffer`.
6. **Compute** (`dkCmdBufDispatchCompute`, SSBO/image bindings, atomics 32-bit).
7. **Secondary command buffers**, fences→semaphores mapping, per-draw state caching to keep command memory
   small (deko3d state persists in the queue: **always rebind what a pass depends on** — this is a top
   source of "works in one scene, black in another" bugs).

**Gate:** the engine's own `tests/` scenes (`--rendering-method mobile`) draw a textured, lit, shadowed 3D
scene from a `.nro`; `--rendering-driver deko3d --single-window` under the PC build is **not** possible,
so all verification is on hardware or in Ryujinx (which runs deko3d NROs and is enough for picture checks).

### P5 — Shader pipeline in the build (≈3 weeks)

1. `RenderingShaderContainerDeko3D` (+`RenderingShaderContainerFormatDeko3D`): header/footer, reflection
   (bindings map, push-constant size, spec-constant table), per-stage DKSH blobs; `set_code_from_spirv()`
   runs §3.D (SPIRV-Cross → rewrite → `uam`), `_from_bytes_*`/`_to_bytes_*` per stage.
2. `ShaderBakerExportPluginPlatformDeko3D::matches_driver("deko3d")` + container format creation.
3. `drivers/deko3d/SCsub` adds SPIRV-Cross for the **editor** build only (dedupe with the Metal copy on
   Apple hosts — put the SPIRV-Cross object list in one place and reuse).
4. `shader_create_from_container()`: copy DKSH into code memory, `dkShaderInitialize`, keep the binding map
   and spec-constant table on the ShaderID.
5. Golden test: bake the whole RD shader set for `mobile` in CI-less mode on the PC; assert every shader
   compiles and the reflection maps round-trip.

**Gate:** a project exported from the PC runs with zero shader compilation on device and no visual
difference vs. a reference Vulkan render of the same scene (compare screenshots of the default 3D scene).

### P6 — 2D/canvas, then Mobile, then Forward+ (≈6 weeks)

1. **2D first** (canvas RD path: `canvas.glsl`, batched vertices, fonts, sRGB, MSAA in 2D): smallest
   surface, exercises textures/samplers/blend/render-pass emulation.
2. **Mobile 3D**: shadows, sky, tonemap/blur, DOF raster, MSAA + resolve, `render_scene_buffers_rd`
   layout, HDR toggle. Expect this phase to find the *real* driver bugs (barriers, load ops, viewport
   flips, `gl_FragCoord` conventions vs. Godot's reverse-Z + Y-flip assumptions — deko3d's origin/clip
   flags must match what the RD shaders assume for Vulkan; verify with a known-orientation test scene and
   fix the device flags, not the shaders).
3. **Forward+**: clustered compute shaders, SSAO/SSIL/SSR, volumetric fog, SDFGI/VoxelGI (heavy compute —
   decide per feature whether to keep it enabled on Switch; report `has_feature()` false where it hurts).
4. **Feature gating**: `RendererRD` asks `has_feature()`; `SUPPORTS_MULTIVIEW=false` also needs a check in
   `renderer_scene_render_rd` paths (XROrigin3D/OpenXR must be off; `modules/openxr` disabled for switch).

**Gate:** a real project (2D + 3D scenes, UI, audio) plays at 720p handheld, ≥30 fps, with no GPU faults,
and docked at 1080p works.

### P7 — Audio, input polish, lifecycle (≈3 weeks, parallel)

`audren` driver (48 kHz stereo, ring buffer, mix on its own thread; `AudioDriverDummy` until then),
HID input (merge both Joy-Con, Pro Controller, touch as `InputEventScreenTouch/Drag`, `swkbd` for
`LineEdit`), dock/undock and `appletHook` messages (suspend/resume ⇒ stop presenting, drop the swapchain
buffers), 3-core affinity for the worker pool + audio + main thread, and `nxlink`-friendly logging
(a socket log sink, non-blocking, per-connection thread — a blocking log sink *will* freeze the game).

**Gate:** suspend/resume in game, 3 minutes of audio without underruns, controller hot-plug (Joy-Con
detach) doesn't crash, and `nxlink` stays connected for a 30-minute session.

### P8 — Performance and robustness (≈4 weeks)

- Memory: suballocator tuning, `DkImageFlags_HwCompression` on render targets (beware: reading back a
  compressed target with `dkCmdBufCopyImageToBuffer` has crashed on real hardware per other ports — use an
  uncompressed staging blit for screenshots), tiled-cache hints, `dkCmdBufDiscard*` for `DONT_CARE`.
- CPU: per-draw state diffing (deko3d state is cheap but not free), command memory sizing from measured
  per-frame peaks with a rollover path (never let `cbAddMem` abort the process — deko3d *aborts* on
  unrecoverable errors, including memory block exhaustion).
- Robustness: wrap every deko3d call site that can fail in a validator returning `ERR_*` from RD
  entry points; use `libdeko3dd.a` (debug) builds behind `switch/deko3d_debug=yes` to get validation
  messages through the log sink.
- Perf budget: GPU frame time and CPU frame time logged next to fps; `svcGetThreadCoreMask` verified.
- Optional later: on-device `uam` for true spec-constant folding, or per-project variant baking.

**Gate:** a shipping-size project holds its target frame time on hardware with the profiler showing no
single dominating driver function; `deko3d_debug` build is clean of validation warnings.

---

## 6. Risk register

| # | Risk | Likelihood | Mitigation / decision point |
|---|---|---|---|
| R1 | `uam` cannot compile Godot's GLSL (TGSI path limits, unsupported constructs) | medium | **P1.5 gate** before any driver work; failures are localized rewrites; fallback = `switch-mesa`+NVK port. |
| R2 | Spec constants cannot be uniformised (non-constant-foldable positions) | low (all 32 sites are bool/uint branches today) | detect at bake, bake variants, fail loudly; re-check whenever core shaders change. |
| R3 | deko3d memblock/handle exhaustion at scale (many buffers/textures) | high if naive | §3.C arena suballocator from day one; P8 measurement; never one memblock per resource. |
| R4 | Emulated render passes + persistent queue state produce "works in menu, black in game" bugs | high | per-pass full state rebinding; `libdeko3dd` validation builds; picture tests per phase. |
| R5 | `getdents`/`readdir` gaps on `sdmc:` | medium | P1 spike with a fallback enumerator over `fsdev`. |
| R6 | Dock/undock resize while swapchain buffers are registered | medium | destroy-and-recreate swapchain; handle in `surface_set_size`; test in P2 gate. |
| R7 | Maxwell renders clipped to the *smallest* bound target (silent clipping, not an error) | medium | assert target sizes agree in `framebuffer_create`; log + emulate as other ports do. |
| R8 | Upstream divergence: shared-file edits rot on rebase | medium | §3.F closed list; prefer build-option gating; CI job that rebases and builds `platform=switch`. |
| R9 | No CI can run the hardware | certain | `devkitpro/devkita64` container job for compile-only + shader bake; hardware testing is manual (documented rig: `nxlink`, socket logs). |
| R10 | Legal/policy: Switch homebrew is reverse-engineered territory | certain | out-of-tree fork, no templates distributed by Godot, README states the constraint. |

---

## 7. Verification strategy

- **Compile-only CI**: `devkitpro/devkita64` container, `scons platform=switch target=template_release`,
  plus the P5 golden shader bake (host `uam` is in the container as `uam`).
- **Hardware rig**: `nxlink -a -p godot/game.nro` to launch, `nxlink -s` for a log socket (non-blocking,
  threaded sink), `ftpsrv` for pulling `sdmc:/` caches, screenshots via an uncompressed staging readback.
- **Emulator**: Ryujinx runs deko3d NROs and is good for picture checks and RenderDoc; never for timing.
- **Per-phase picture tests**: keep a small project with (a) a known-orientation textured quad, (b) a
  depth-testing cube, (c) an MSAA + resolve target, (d) a compute-writes-to-image pass, (e) a
  spec-constant-driven variant toggle. Each phase's gate runs these.
- **Regression**: once M5 exists, add a "render N frames, hash framebuffer" harness on hardware, recorded
  manually per change (the cheap version of what commercial console teams do).

---

## 8. Effort and sequencing

| Phase | Weeks | Can run in parallel with |
|---|---|---|
| P0 scaffold | 1 | — |
| P1 OS layer | 2 | P1.5 |
| P1.5 shader spike | 1 | P1 |
| P2 context/swapchain/clear | 2 | P3 |
| P3 export plugin | 2 | P2 |
| P4 RD resources + draws | 7 | P7 (audio/input) |
| P5 shader pipeline | 3 | P4 |
| P6 2D → Mobile → Forward+ | 6 | P7 |
| P7 audio/input/lifecycle | 3 | P4/P6 |
| P8 perf/robustness | 4 | — |
| **Total** | **~26–36 (serialized ~22)** | |

MVP = P0–P5 + P6.1 (2D) + P6.2 (Mobile) + P7 → **~16–20 weeks**.

---

## 9. Immediate next actions (first commits)

1. ~~`platform/switch` scaffold (P0).~~ **Done — see §11.**
2. P1 spike on `sdmc:` I/O + `DirAccess` (blocking question for everything else).
3. P1.5 shader spike script committed under `platform/switch/tools/check_shaders.py`
   (dump SPIR-V → SPIRV-Cross → rewrite → `uam` → report), run over ~12 core shaders. **This decides the
   project.**
4. Only then: `drivers/deko3d` skeleton + `RenderingContextDriverDeko3D` + clear frame.

Suggested first commands in this checkout:

```bash
export DEVKITPRO=/c/Development/devkitPro
scons platform=switch target=template_debug -j8          # after step 1
/c/Development/devkitPro/tools/bin/uam.exe -s frag -o /tmp/x.dksh /tmp/x.glsl   # sanity, verified working
```

---

## 10. Reference map

Godot side: `servers/rendering/rendering_device_driver.h` (152 virtuals, `get_shader_container_format()`),
`servers/rendering/rendering_context_driver.h`, `servers/rendering/rendering_shader_container.h`
(`set_code_from_spirv`, reflection structs), `drivers/d3d12/rendering_shader_container_d3d12.cpp` (the
model for "container that owns compiled code"), `drivers/metal/SCsub` (how SPIRV-Cross is vendored),
`editor/export/shader_baker/shader_baker_export_plugin.cpp`,
`editor/shader/shader_baker/shader_baker_export_plugin_platform_{d3d12,metal,vulkan}.cpp`,
`drivers/unix/os_unix.cpp` / `platform/android/os_android.*` (the OS subclassing pattern),
`servers/display/display_server_headless.*` (minimal DisplayServer).

deko3d side (all in `$DEVKITPRO/libnx/include/deko3d.h` + `deko3d.hpp`):
`DkDeviceMaker` (clip-space/origin flags), `DkMemBlockMaker` (`Code`/`Image`/`CpuUncached` flags,
0x1000 alignment), `DkCmdBuf` + `dkCmdBufCallList`/`FinishList`, `dkCmdBufPushConstants`,
`dkCmdBufBindUniformBuffers`/`StorageBuffers`/`Textures`/`Images`,
`dkCmdBufBindImageDescriptorSet`/`SamplerDescriptorSet` + `dkMakeTextureHandle`,
`dkCmdBufBindRenderTargets` + `dkCmdBufClear*`/`Discard*`, `dkCmdBufBarrier`,
`DkQueue`/`dkQueueAcquireImage`/`dkQueuePresentImage`, `DkFence`, `DkSwapchain`,
`dkImageLayoutInitialize`/`dkImageInitialize`/`dkImageViewInitialize`, `dkSamplerDefaults`,
`DkShader`/`DkShaderMaker` + DKSH layout (`DKSH` magic, control/code sections,
`DK_SHADER_CODE_ALIGNMENT`, `DK_SHADER_CODE_UNUSABLE_SIZE`).
Docs worth reading once, in full: `deko3d`'s `Primer.md` and `uam`'s `README.md` (dialect differences).

---

## 11. P0 log (done)

Built and verified on Windows 10/11 with devkitPro at `C:\Development\devkitPro`:

```
scons platform=switch target=template_debug   -j8   # -> bin/godot.switch.template_debug.arm64.nro   (52 MB)
scons platform=switch target=template_release -j8   # -> bin/godot.switch.template_release.arm64.nro (56 MB)
```

Both links are clean (no text relocations, `ELF64 / AArch64 / DYN (PIE)`, `elf2nro` produces a valid
`NRO0` module with the generated `.nacp`). `scons platform=list` reports `switch`.

Delivered in this phase:

```
platform/switch/detect.py                  devkitPro discovery, cross toolchain, flags, link, PIC lib paths
platform/switch/SCsub                      sources + ELF→NRO post-action
platform/switch/platform_switch_builders.py   nacptool + elf2nro wrapper
platform/switch/godot_switch.cpp           main(), sockets early, nxlink stdout redirect, profiler hooks
platform/switch/os_switch.{h,cpp}          OS_Switch : OS_Unix (services, ticks, entropy, data dirs, run loop)
platform/switch/switch_glue.{h,c}          the only translation unit that sees <switch.h>
platform/switch/platform_config.h          alloca, PTHREAD_NO_RENAME
platform/switch/sys/un.h                   <sys/un.h> shim (Horizon OS has no Unix domain sockets)
platform/switch/README.md                  build/run instructions + platform notes
```

Decisions made while implementing, worth keeping:

- **`OS_Switch` derives from `OS_Unix`** and the build defines `UNIX_ENABLED`, so file/dir/thread/
  socket drivers are the shared Unix ones. All Horizon-specific code is additive.
- **The libnx/engine header collision is real** (`Mutex`, `Thread`, `Event`, `Handle`): one C file
  (`switch_glue.c`) includes `<switch.h>` and exposes a plain C interface; no engine header is ever
  combined with libnx's.
- **The main loop lives in `OS_Switch::run()`** (not `OS::run()`, which no longer exists in 4.8) and
  pumps `appletMainLoop()` so HOME/sleep requests shut the engine down cleanly.
- Time comes from `armGetSystemTick()`/`armGetSystemTickFreq()` with overflow-safe integer math;
  `OS_Unix`'s `clock_gettime()` would also work, but the SVC tick is cheap and exact.

**First hardware run (hbmenu)**: the NRO appears in hbmenu and launches, shows a black screen and exits
after ~2 s. That is the expected path with no `.pck` and no rendering driver yet — and it produced *no*
logs, because only `stdout` was written and hbmenu does not redirect it. Fixed in the follow-up below.

**Second hardware run** (`godot.log`, Horizon 23.5.0): the log confirms the gate and two facts that
matter:

```
Switch: booting Godot Godot Engine v4.8.beta.custom_build (c51ff06e88...), argc=1.
Switch: 23.5.0 on ARM Cortex-A57, 3 core(s), applet type 0.
Switch: executable 'sdmc:/switch/godot'.
ERROR: Error: Couldn't load project data at path "sdmc:/switch". Is the .pck file missing?
   at: setup (main/main.cpp:2115)
```

- **applet type 0** ⇒ full-memory (title override) mode, 3 cores, `hosversion` reports correctly.
- The failure is the predicted missing-`.pck` path, which also proves `FileAccess` works (the `.pck`
  probe and `project.godot` probe ran without crashing) and that `print_ready`/logger routing works.
- **Bug found**: `argv[0]` from hbmenu is the *folder* (`sdmc:/switch/godot`), not the NRO path. Godot
  derives the resource-pack location from `get_executable_path()`, so it looked for
  `sdmc:/switch/godot.pck` (one level up, and with the wrong basename). Fixed by resolving the real
  `.nro` inside that folder (`switch_glue_find_nro_in()`), see below.

**P0 follow-up 2 (done): paths, arguments, overrides**

- `get_executable_path()` resolves `argv[0]` to the actual `.nro` by scanning the directory
  (`switch_glue_is_directory()` / `switch_glue_find_nro_in()`), falling back to `<dir>/godot.nro`.
  With that, `<nro dir>/<nro basename>.pck` and `<nro path>.pck` are both discovered.
- `sdmc:/switch/godot/args.txt`: whitespace-separated arguments appended to the loader's own, because
  hbmenu passes none (`nxlink --args` also works).
- Debug templates build with `disable_path_overrides=no`, so `--path <dir>` and `--main-pack <pck>` can
  be used for bring-up before the export plugin exists. Release templates keep them disabled.

**P0 follow-up (done): always-on logging + a hardware smoke test**

- `platform/switch/logger_switch.{h,cpp}`: `SwitchFileLogger`, a `Logger` that appends to
  `sdmc:/switch/godot/logs/godot.log` through stdio (`FileAccess` is not registered yet when it is
  created), flushes every line, keeps the previous run as `godot.prev.log`, and creates its own
  directories. Installed from the `OS_Switch` constructor, so it captures everything from the first
  line on, whatever the launch method.
- Early diagnostics through `OS::print()` (not `print_line()`, which falls back to stderr before
  `CoreGlobals::print_ready`): version/HOS/applet type/cores/executable/data dir/log path, the boot
  banner and every command-line argument, and the engine exit code.
- `OS_Switch::run_smoke_test()` + `--switch-smoke-test` (or the empty marker file
  `sdmc:/switch/godot/smoke_test`, because hbmenu passes no arguments): clock, entropy, directories,
  file roundtrip, directory listing, thread spawn/join, with `SMOKE TEST: PASS/FAIL` and exit code.
  It needs no `.pck`, so it is the real P0/P1 gate before the export plugin exists.

**Third hardware run** (`boot.txt` + `godot.log`, build `Nov 24 2026 13:39:58`, launch dir
`sdmc:/switch/last-pod-home/`): **P0 gate closed.**

- `boot.txt` (written before any engine initialization) and the log both carry the build time, so
  "which binary ran" is now answered on the device.
- `argv[0]` was the full `.nro` path this time (earlier it was the folder) — both are handled.
- `args.txt` is read from the launch folder: `argc=7 (loader passed 1)`, and the engine reports
  `app dir 'sdmc:/switch/last-pod-home': 2 file(s)` with sizes.
- **`readdir` works over `sdmc:`** — `DirAccess::get_files()` returned the folder contents with correct
  sizes. P1 does not need a `fsdev`-based enumerator.
- The log is written to `<app dir>/logs/`, `user://` maps to `<app dir>`, nothing is written outside
  the launch folder.
- The smoke test ran: `<app dir>/smoke_test/hello.txt` contains the roundtrip payload, i.e. write, read
  back, directory create and listing all work on `sdmc:`.
- Only failure: `Invalid project path specified` because `args.txt` pointed `--path` at
  `sdmc:/switch/godot/last-pod-home` while the project lives elsewhere. Not a platform issue; the engine
  now reports `--path '<x>': dir=<0|1>, project.godot=<0|1>` so a wrong path is self-explaining.

Still to verify on hardware (needs a console or a `deko3d`-capable emulator) before P0 can be called
closed:

1. The smoke test passes (`SMOKE TEST: PASS`); `<app dir>/smoke_test/hello.txt` exists afterwards.
2. `DirAccess` over `sdmc:` lists and writes (the first half of P1's gate — if `readdir` is missing
   on the target firmware, `DirAccessUnix` needs a `fsdev`-based enumerator).
3. `get_data_path()` (`sdmc:/switch/godot`) is created/persisted.

Known-open items for the next phases (not blockers):

- The console binary is ~52 MB (ICU, HarfBuzz, Jolt, mbedTLS all builtin). P3 should ship a build
  profile that trims disabled features.
- `-s` is used for template builds (upstream default when `debug_symbols` is off), so NRO crash
  traces need `debug_symbols=yes dev_build=yes`.
- `template_debug` and `template_release` currently differ only in flags; there is no export plugin
  yet, so no `.pck` path is exercised.

---

## 12. P3 first cut (done)

`platform/switch/export/` adds `EditorExportPlatformSwitch`. It is editor-side code, so the console
template does not compile it; the host editor does (`editor/SCsub` picks up `platform/*/export/*.cpp`).

- `--export-pack` works through the base implementation (`save_pack`), so a `.pck` can be produced
  without any template.
- `export_project` builds the `.nro`: it copies a prebuilt `.nro` template, or runs `nacptool` +
  `elf2nro` on an ELF template so the game gets its own title, author, version, title ID and icon.
- The pack is written next to the executable as `<nro basename>.pck`, which is the name the engine
  resolves automatically (`project_settings.cpp` looks for `<exe dir>/<exe basename>.pck`).
- `has_valid_project_configuration()` warns while `rendering/rendering_device/driver` is not `deko3d`,
  and does not block pack export.

Not done yet: `.pck` fused into the NRO via romfs, `shader_baker` feature registration (needs the
deko3d driver), icons/doc XML for the editor, and `--export-patch`.

---

## 13. Real project run (P0/P1/P3 evidence)

A `.pck` exported with `--export-pack` was placed next to the `.nro` and launched:

- the pack was picked up (`<nro basename>.pck`), the engine banner printed, the main scene loaded and
  a script printed (`Enemy: PATROL`);
- black screen is expected: no DisplayServer and no rendering driver yet (P2);
- the debug build printed `Can't emit non-existing signal "script_changed" / "property_list_changed"`
  once per scripted resource. The same `.pck` runs clean on a host editor build, so it is specific to
  this build. The check that prints it is `#ifdef DEBUG_ENABLED` only and behavior is unaffected.
  Likely a `GDType` inheritance/ordering issue (a supertype finalized before its own `ADD_SIGNAL`s);
  the platform-specific difference under suspicion is link section handling (`--gc-sections`), so
  `switch_gc_sections=no` exists as a bisect knob. Tracked for P8.
- With no input driver there was no way to quit; `OS_Switch::run()` now polls libnx `hid` for the Plus
  button and exits cleanly (`Switch: quit requested (Plus).`).

---

## 14. P1.5 - shader feasibility spike (in progress)

Tooling added (host-side, no console needed):

- `platform/switch/tools/spv2glsl.cpp`: SPIR-V (or SMOL-V, as Godot stores it) -> the GLSL dialect `uam`
  accepts. Applies the two planned rewrites: descriptor bindings flattened into deko3d's per-stage
  slots (push constants at 14, spec constants at 15, UBOs 0-13, SSBOs 0-15, textures 0-31, images 0-7),
  and specialization constants turned into a `GodotSpecConstants` uniform block.
- `platform/switch/tools/shader_spike.py`: unpacks the shader-baker containers, converts every stage,
  runs `uam`, and reports pass/fail per shader family.

How to obtain the inputs: export any project with `shader_baker/enabled=true` for the Vulkan driver
(the editor needs a real GPU, not `--headless`). The containers land in
`<project>/.godot/exported/<id>/shader_baker/<os>/vulkan/<ShaderRD>/<hash>/<hash>.vulkan.cache`.

State after the second iteration (Mobile renderer corpus, 73 stages, all containers parsed):

- the chain works end to end: containers -> payloads -> SMOL-V decode -> GLSL -> `uam` -> DKSH;
- 26 shaders compile, so `uam` does accept the dialect including the spec-constant block;
- one real, fixable `uam` rejection was found and fixed: the push-constant block is emitted as a UBO
  but carries no binding decoration, which `uam` rejects with "block has no binding";
- the extractor now parses `RenderingShaderContainer` properly (`ContainerHeader`, 64-byte
  `ReflectionData`, per-set uniform counts, spec constants, stage list, then per-shader `ShaderHeader`
  + code; the file is prefixed by `ShaderRD`'s own 16-byte header, hence the `GRSC` scan). 41
  containers, 73 stages, none unparsed. **56 compile (76.7%)**;
- failures, all three classes understood:
  1. `EXPLICIT_FP16` (8 stages, only `SceneForwardMobileShaderRD`): the Vulkan-baked SPIR-V uses real
     `float16_t`, and uam's mesa/nouveau frontend has no `GL_AMD_gpu_shader_half_float`. Godot only
     defines `EXPLICIT_FP16` when the device reports half-float support
     (`scene_shader_forward_mobile.cpp:601`), so a deko3d bake (which will not report it) never
     produces these; with fp16 excluded the rate is 56/65 = 86%;
  2. block layout (9 stages: bokeh DOF, particles copy, sort, tonemap mobile): Vulkan push constants are
     `std430` (`vec3` then `float` at offset 12), which SPIRV-Cross cannot express as `std140`, and uam
     rejects `std430` on a uniform block. Fix (P5): rewrite the block's member offsets to std140 in the
     SPIR-V (`set_member_decoration(DecorationOffset)`) and have the driver marshal values with the
     same layout - we own both ends;
  3. nothing else.

Verdict: the pipeline is viable. `uam` accepts the dialect (spec-constant block, flat bindings,
combined samplers) for every shader that does not use fp16 or a std430-packed push-constant block.

---

## 15. P2 first cut (in progress)

Added, and building/linking against `libdeko3d` (or `libdeko3dd` for validation):
`deko3d_presenter.{h,cpp}`, `display_server_switch.{h,cpp}`, plus glue helpers for the default window
(`switch_glue_get_default_window`, `nwindowSetDimensions`/`nwindowGetDimensions`) and
`DisplayServerSwitch::register_switch_driver()` called from `main()`.

- `Deko3DPresenter` owns a `DkDevice` (`DepthZeroToOne | OriginUpperLeft`), a graphics+compute queue, a
  3-image `DkSwapchain` on `nwindowGetDefault()`, and a command buffer; each frame it acquires an image,
  binds it, sets viewport/scissor, clears and presents. It recreates the swapchain on dock/undock
  (`appletGetOperationMode`: 1280x720 / 1920x1080) and drops the old buffers first, because the window
  refuses new dimensions while buffers are registered.
- `DisplayServerSwitch` registers as display driver `"switch"` (the table keeps headless last, so
  `"default"` selects it) and implements the full `DisplayServer` interface; `swap_buffers()` presents.
  The dummy rasterizer calls it through `RasterizerDummy::end_frame`.
- The rendering driver list is still `{"dummy"}`: `DEKO3D_ENABLED`/`drivers/deko3d` arrive with the
  actual `RenderingDeviceDriver` in P4, so `--rendering-method dummy --rendering-driver dummy` is the
  supported combination.
- Link order matters: `-ldeko3d[d]` must come **before** `-lnx` (its debug build resolves
  `nvGpuChannel*`/`errorApplication*` from libnx).

Not done in P2 yet: input driver, audio, and the RenderingDevice driver itself.

---

## 16. First project run on P2 (pack + swapchain)

`last-pod-home.pck` loaded, the main scene ran and the swapchain presented a solid colour, docked and
handheld. Fixes from that run:

- `window_set_vsync_mode()` / `window_get_vsync_mode()` are implemented (they were falling back to the
  base class, which warns and returns `VSYNC_ENABLED`, spamming the log once per frame because the game
  sets the mode every frame). The mode drives `dkSwapchainSetSwapInterval` (1 = paced, 0 = immediate).
- `mouse_set_mode()` is a no-op override: the game calls `Input.set_mouse_mode()`, which otherwise warns.
- The Plus-to-quit path logs the pad button mask (once a second while something is held) so a pad that
  never registers is visible in the log instead of looking like a dead button.
- **Bug found from that log**: the mask never printed, i.e. `padUpdate()` reported nothing. Cause:
  `padConfigureInput()` was never called, so the application's supported style set was empty and libnx
  ignored every controller. libnx requires `padConfigureInput(1, HidNpadStyleSet_NpadStandard)` before
  `padInitialize*` (every devkitPro example does it). Fixed; a startup warning now reports an empty
  style set. This is the classic libnx pad trap and would have broken the real input driver in P7 too.

Still open from that run: `Can't emit non-existing signal "script_changed"/"property_list_changed"`
(debug-only diagnostics, PLAN.md §13).

### Exit path and the launcher

Plus-quit works (`Switch: pad buttons down 0x400` then `quit requested (Plus)`, exit code 0), but with
Sphaira the whole menu closed: Sphaira chainloads NROs with `envSetNextLoad`, so it is replaced by the
game and there is no parent applet to resume - Horizon then shows the HOME menu. hbmenu keeps itself
resident, which is why the same build returned to hbmenu earlier.

Added `relaunch_on_exit.txt` (path to the launcher's NRO, read from the app dir at exit): when present
and the loader supports `envSetNextLoad`, the engine chainloads it on quit, which is the only way to
land back in a chainloading menu. Kept opt-in so the default exit behavior is unchanged.

---

## 17. P4 (first slice): deko3d RenderingDevice driver

`drivers/deko3d/` exists and both templates link with it:

| File | Purpose |
| --- | --- |
| `deko3d_common.h/.cpp` | slot layout (14 UBO / 16 SSBO / 32 textures / 8 images), format, primitive, blend, compare, stencil, wrap, cull mappings |
| `rendering_context_driver_deko3d.h/.cpp` | owns the single `DkDevice` + `DkQueue`, surfaces (opaque native window + size + vsync) |
| `rendering_device_driver_deko3d.h/.cpp` | the 152-virtual driver: memory, buffers (incl. persistent dynamic ring), textures + views, samplers, vertex formats, fences, queues, pools, command buffers, swapchain + present, render passes/framebuffers (emulated), shaders from DKSH, uniform sets, pipelines, commands |
| `rendering_shader_container_deko3d.h/.cpp` | container format `UDEK`, per-stage payload = baked DKSH (`DKSH` magic); `_set_code_from_spirv()` refuses, because baking happens on the host |

Build wiring: `deko3d` SCons option (default on), `drivers/SCsub`, `DEKO3D_ENABLED` in `detect.py`,
`supported = ["deko3d"]`, `display_server.cpp` (`can_create_rendering_device()` /
`is_rendering_device_supported()` try it first), and `DisplayServerSwitch` creates the context driver
plus `RenderingDevice` when `--rendering-driver deko3d` is passed, presenting through
`RenderingDevice::swap_buffers()` instead of the temporary clear.

Notes / known limits:

- One device and one queue for the whole process (Horizon has a single GPU channel); the queue is owned
  by the context driver so the swapchain and the driver share it.
- Surface IDs are 1-based so 0 keeps meaning "invalid".
- Indirect draws with a count buffer, raytracing, VRS, timestamps and native texture wrapping are not
  supported and report as such instead of silently misbehaving.
- Still missing for a frame to actually draw: descriptor-set memory for textures/images/samplers
  (P4b), which needs the slot layout that the bake step emits, and the DKSH payload itself (P5).

Next: P4b (descriptor sets + draw path, verified with a triangle drawn through RenderingDevice), then
P5 (bake with `uam` at export, including the fp16/std140 rewrites from P1.5).

### Relaunch-on-exit, take 2

The first attempt logged `relaunching '<path>' on exit` (so `envSetNextLoad()` returned success) and the
console still went to the HOME menu. `envSetNextLoad()` **does not validate the path**: it records the
string and reports success, so a wrong or missing file is indistinguishable from the loader ignoring the
request. Now the engine checks the target before handing it over:

- `relaunch_on_exit.txt` may point at an NRO *or* at its folder (`switch_glue_find_nro_in()` picks the
  NRO inside it, the same rule the launcher uses);
- a missing target prints `Switch: relaunch target '<path>' not found, exiting to the HOME menu.`;
- a valid one prints `Switch: relaunching '<path>' (<n> bytes) on exit.`, so the size in the log proves
  the path resolves.

If the log shows a resolved target and the HOME menu still comes up, the loader refused the chainload
(Sphaira replaced itself when it launched the game, so there may be nothing left to hand over to). The
reliable way to quit into a menu is launching from a resident one - hbmenu stays alive, so the same build
returns to it.

### P4a on hardware, first try

`--rendering-method mobile --rendering-driver deko3d` aborted before any driver code ran:

```
Unknown renderer name 'mobile', aborting.
```

`main.cpp` builds the list of drivers valid for `forward_plus`/`mobile` from `VULKAN_ENABLED`,
`D3D12_ENABLED` and `METAL_ENABLED`; an empty list is reported as "unknown renderer name", not as
"unsupported driver". `DEKO3D_ENABLED` is now part of that list. Lesson: registering a driver means
touching three places, not two - `DisplayServer`'s driver list, `display_server.cpp`'s RD probing, and
`main.cpp`'s renderer/driver validation.

### P4a on hardware, second try

The driver got as far as reporting the device (`Deko3D deko3d - Forward Mobile - Using Device #0:
NVIDIA - NVIDIA Tegra X1 (T214)`), then `RenderingDevice::initialize()` failed in frame setup:

```
ERROR: Failed to create frame data.
```

Cause: `semaphore_create()` returned ID 0 because deko3d has no semaphores, and `RenderingDevice` takes
a false id to mean "creation failed". The driver now hands out a constant non-zero id (ordering comes
from the single queue), and does the same for timestamp query pools, whose results read back as zeros.
`timestamp_query_pool_get_results()` no longer leaves the caller's buffer untouched.

Two smaller fixes from the same log: `device_get()` used `ERR_FAIL_UNSIGNED_INDEX` with a size of 0, so it
always complained; and a command pool now owns the command buffers created from it, so
`command_pool_free()` releases their `DkCmdBuf` and memblock (the "Pages in use exist at exit" report).

### P4a on hardware, third try: RenderingDevice comes up, then a silent crash

Two more fixes landed and the device now initializes end to end:

```
Deko3D deko3d - Forward Mobile - Using Device #0: NVIDIA - NVIDIA Tegra X1 (T214)
Switch: rendering device created with deko3d.
```

and then the process dies with no further output - a fault or a deko3d abort, not an error path.

Two diagnostics were added for that:

- **`DkDeviceMaker.cbDebug`** is wired to an `ERR_PRINT` that includes deko3d's context string, result code
  and message. In the debug build deko3d throws on API misuse; previously that happened off-log and
  looked like a bare crash. This is now the first thing to look for in the next log.
- A breadcrumb before the first present (`Switch: presenting the first rendered frame.`) separates
  "crashed while the renderer was initializing" from "crashed while presenting".

Also fixed: the build stamp. `__DATE__` is baked into `godot_switch.cpp`, so it only changed when that
file happened to be recompiled - three different builds all reported `16:11:48`, which made the logs
ambiguous. The stamp now comes from a generated `platform/switch/switch_build_stamp.h` (rebuilt on every
build via `AlwaysBuild`), so `build <time>` in the log identifies the binary.

### Locating the silent crash: driver call trace

No `Switch: deko3d error` line, so the process is faulting rather than being rejected by deko3d, and
Horizon gives no backtrace. The debug build now prints a short trace of the driver's entry points
(`Switch: deko3d call <name>`, first 96 calls): the last line printed names the call that was executing
when the process died, which is enough to localize the fault without a debugger. Remove it once P4b
draws.

### The silent crash: a null compositor factory

The call trace showed the last thing that happened was `buffer_create` during `RenderingDevice::initialize`;
**no driver call at all** followed, and the process died right after `Using "default" pen tablet driver...`,
which is the line immediately before `RenderingServerDefault::init()`.

Cause: `RendererCompositor::create()` calls through the `_create_func` function pointer, which is only set
by `RasterizerDummy::make_current()` (dummy path) or `RendererCompositorRD::make_current()`. Every other
display server that creates a RenderingDevice calls `RendererCompositorRD::make_current()` right after
`rendering_device->initialize(...)`; `DisplayServerSwitch` did not, so RenderingServer called a null
pointer and died silently. Fixed, together with the missing `rendering_device->screen_create()`, which is
what creates the swapchain that `swap_buffers()` presents.

### P4a: first real deko3d rejection (and why the debug callback matters)

With the compositor fixed, the Mobile renderer started creating resources and deko3d aborted on the first
texture:

```
dkMemBlockCreate - dk_memblock.cpp:159: misaligned size: maker->size (DK_MEMBLOCK_ALIGNMENT)
```

`DK_MEMBLOCK_ALIGNMENT` is 0x1000; the driver passed requested sizes straight to `dkMemBlockCreate`. Every
allocation now goes through `_mem_block_create()`, which rounds up to that alignment, and texture/swapchain
memory rounds up to `max(image layout alignment, DK_MEMBLOCK_ALIGNMENT)` (the per-image offset in a shared
block has to keep the image alignment too).

This is also the case that justified wiring `DkDeviceMaker.cbDebug`: deko3d's message names the exact call
and the exact rule violated, which turns "silent crash" rounds into one-line fixes. Keep it enabled until
P4b draws.

### P4a: format capabilities and 3D images

Two failures in the same log, both in the texture path:

1. `Format 'D16_Unorm' does not support usage as depth-stencil attachment.` - `RenderingDevice` asks the
   driver which usages a format supports (`texture_get_usages_supported_by_format()`), and the driver was
   answering "everything" for every format. Depth/stencil formats now report only depth-stencil
   attachment and sampling (copy bits only for the ones the 2D engine can handle); colour formats keep
   colour attachment / storage / copies.
2. `DkImageFlags_Usage2DEngine not supported with 3D images` - the 2D-engine flag was set for every
   texture type. It is now only set for 1D/2D/cubemap images.

Both are the kind of thing a Vulkan driver would silently accept and Tegra rejects, so the deko3d debug
callback is paying for itself repeatedly.

### P4a: image views and copy pitch

All the renderer's default textures now create successfully. The next rejection was in the first upload:

```
dkCmdBufCopyBufferToImage - dk_image.cpp:153: cannot use layerOffset/layerCount in DkImageView with
DkImageType_3D images
```

- `TextureInfo::view_get()` set a one-layer range on every view. For 3D images the slice is addressed by
  the image rect's `z`, so the layer range is now only set for non-3D images.
- Found next door while in there: `DkCopyBuf.rowLength` is measured in **texels**, but
  `BufferTextureCopyRegion.row_pitch` is in **bytes**. The copy now divides by the format's pixel size
  (and falls back to the region width), for both uploads and readbacks.

### P4a: the GPU timeout on the first real frame

The engine started and ran the main loop (with the expected shader failures), but the first submission
put the GPU into a fault:

```
dkFenceWait: Queue (0) entered error state ... GPU timeout
```

Cause: swapchain framebuffers. `RenderingDevice` renders to the screen through a framebuffer that wraps
the *acquired swapchain image*, not through render target textures. Mine carried an empty attachment
list, so `command_begin_render_pass()` bound a null colour target, cleared it and submitted - the GPU
never completed, and every later `dkQueueFlush()` threw, which is what killed the process on quit.

Fixed: `FramebufferInfo` can now wrap a swapchain slot, allocated from the same pool as other
framebuffers (it was `memnew`'d but freed through the allocator before), and `command_begin_render_pass()`
binds `swap_chain->image_views[slot]`.

Also made a dead queue non-fatal: `dkQueueIsInErrorState()` is checked before submitting or flushing, a
single warning is printed, and the engine keeps running instead of throwing a dialog on exit.

Remaining wall is unchanged and structural: no shader can be produced at runtime (`glslang` is not built
for Switch, and SPIR-V cannot become DKSH on device), so the Mobile renderer runs with null shaders and
draws nothing. That is P5.

### P4a: the first submission, take 2

The GPU still timed out on the first submit (`dkFenceWait: Queue (0) entered error state ... GPU
timeout`) even with swapchain framebuffers fixed, and the same submit then failed a `dkSwapchainCreate`
later on. The submit in question is an upload: `texture_create` x2, `command_buffer_end`,
`command_queue_execute_and_present`.

Two changes to make the next run conclusive:

- **Every image is now created with `DkImageFlags_UsageRender`.** The engine clears textures by binding
  them as render targets, and binding an image without that flag faults the GPU instead of failing
  cleanly - a very plausible cause for a hang on the very first upload/clear.
- The debug trace budget went from 96 to 400 calls, and the first 12 texture uploads print their exact
  parameters (format, rect, `rowLength`, `imageHeight`, buffer offset, bytes per pixel, mip/layer counts),
  so if the copy itself is at fault the numbers will show it (e.g. a row length in texels that is not
  pitch-compatible, or a rect larger than the image).

### P4a: narrowing the GPU timeout

The upload parameters from the trace are sane (4x4 RGBA8, `rowLength=4`, `buf_off` stepping by 64), and
they complete without faulting, so the 2D-engine copies are fine. The submit that hangs comes *after* the
uploads and contains no copy at all, which leaves the clear/barrier path. Three changes:

- `command_pipeline_barrier()` no longer emits `dkCmdBufBarrier(DkBarrier_Full, 0)`; deko3d orders hazards
  within a command list, so the barrier was both unnecessary and a plausible stall source.
- `command_clear_color_texture()` / `command_begin_render_pass()` now take **2D views** for render target
  binding (`view_get(..., force_2d)`); sampling a cubemap keeps the cubemap view. Binding a cubemap view as
  a target is not something deko3d accepts.
- The clear path is traced too (`Switch: clear colour tex <format> type=... mip/layer`), and the trace
  budget is 600 calls, so the next log shows exactly which command the hanging submit contains.

Also: a dead queue no longer makes `swap_chain_resize()` fail (that produced the trailing
`dkSwapchainCreate: initialization failure` plus a dialog after the fault).

### P4a: the queue fault is not fatal any more, so the log runs long

The engine now keeps running after the fault (the queue guard works): the log grew to 134k lines / 4 MB of
shader failures instead of dying at the first submit. The single real fault is still one `dkFenceWait`
reporting `GPU timeout`, and it happens on a submit that contains a `copy_buffer_to_texture` - after
several earlier copies of the same kind succeeded.

To pin the timeline, the debug build now prints:

- `Switch: frame <n> begins` (first 12 and then every 200th frame),
- `Switch: submit #<n> (<buffers>, <swapchains>, frame <k>)`,
- `Switch: present #<n> slot <s> (<w>x<h>)`.

That answers, in one run: how many frames were drawn, whether any present happened at all, and whether the
fault follows a present (present path) or a copy (upload path).

### P4a: timeline, and separating the two faults

The timeline prints settled two things at once:

- `Switch: submit #0 (1 buffer(s), 0 swapchain(s), frame 2)` - the fault happens on the **first submit
  ever**, and it carries no swapchain, so presenting is not involved. It is an upload/clear submit.
- Every `dkFenceWait`/`dkQueueFlush` after that reports the queue's stale error, which is why the log kept
  growing with shader noise; the *only* real fault is that first submit.

Also clarified by the user: the process keeps running with a black screen and only dies when quitting.
That is the same error state being hit on teardown (`dkQueueWaitIdle` in `swap_chain_free()` and in the
context driver's destructor throw once the queue has faulted), so teardown is now guarded as well.

For the first submit, the remaining suspect is the cubemap uploads (`type=6`, faces 0..5 of a 4x4 cubemap):
a single cube face is now copied through a 2D view, the same rule render targets follow. The upload trace
budget is 512, and each line now carries the source buffer size and the computed byte extent, so an
out-of-range read would be visible directly.

### P4a: the GPU timeout was an unaligned copy source

The last upload before `submit #0` is the one that faults:

```
Switch: upload R8_Unorm type=1 mip=0 layer=0 rect=(0,0,0 64x16x1) rowLength=64 imageHeight=16 buf_off=4364/16384
```

`4364` is not 16-byte aligned, while every earlier copy happened to land on a multiple of 64. deko3d's
2D engine requires aligned source addresses and row pitches, so the copy faulted the GPU and the queue
went into its permanent error state (which then surfaced as "GPU timeout" at the next `dkFenceWait`, and
as a dialog on quit).

Cause: `RenderingDevice::_texture_alignment()` is
`lcm(format_pixel_size, api_trait_get(API_TRAIT_TEXTURE_TRANSFER_ALIGNMENT))`, and the driver never
overrode that trait, so it defaulted to 1 and RenderingDevice packed uploads back to back. The driver now
reports `API_TRAIT_TEXTURE_TRANSFER_ALIGNMENT = 16` and `API_TRAIT_TEXTURE_DATA_ROW_PITCH_STEP = 16`, which
makes the engine align staging offsets and row pitches. A debug warning also fires if an unaligned source
address ever reaches the driver again, instead of letting the GPU hang.

### P4a: instrumenting the first submit

Alignment was a real bug (the copy source moved from offset 4364 to 4400 once
`API_TRAIT_TEXTURE_TRANSFER_ALIGNMENT` was reported) but the fault survived it, so the copy is not
necessarily what faults. Since the crash is reproducible without any input - the engine simply dies after
running long enough - what matters is which commands `submit #0` contains.

Each command buffer now records a short op list while recording (`copy_buffer_to_image <fmt> <w>x<h>
mip/layer bufoff/row`, `clear_color <fmt>`, `clear_depth`, `begin_render_pass <swapchain|textures>`,
`draw[_indexed] <count>`), and the first four submits print it:

```
Switch: submit #0 (1 buffer(s), 0 swapchain(s), frame 2)
Switch:   op copy_buffer_to_image ...
Switch:   op ...
```

That turns the next round into a definite answer instead of another hypothesis.

---

## 18. P5 (first slice): what baking actually requires

Three facts were established empirically, and they shape the rest of the work.

**1. `uam` is an OpenGL GLSL compiler, not a Vulkan one.** `layout(set = 0, binding = 0)`
is rejected with `unrecognized layout identifier 'set'`; flattened `layout(binding = N)`
compiles. So the export step must rewrite Godot's Vulkan GLSL before compiling, using the
flat slot layout the driver binds against (uniform 0..13, storage 0..15, texture 0..31,
image 0..7, push constants at 14).

**2. `uam` needs GLSL 460 builtins.** `gl_VertexIndex`/`gl_InstanceIndex` are Vulkan
spellings; `gl_VertexID`/`gl_InstanceID` compile.

**3. The `.dksh` layout is** (verified against `uam` output and devkitPro's `CShader`):

```
DkshHeader { magic 'DKSH', header_size (24), control_size, code_size, programs_offset, program_count }
[control block: control_size bytes, starting at file offset 0]
[code: code_size bytes]
```

and deko3d consumes it as `dkShaderMakerDefaults(&maker, code_mem, code_offset)` +
`maker.control = <control block>` + `dkShaderInitialize()`, with the code placed at
`DK_SHADER_CODE_ALIGNMENT` (0x100).

### Done

- `shader_create_from_container()` now parses the DKSH header and initializes the stage exactly like the
  devkitPro sample: control block copied into scratch memory, code copied into a memblock aligned to
  `DK_SHADER_CODE_ALIGNMENT`, `programId = 0`.
- `platform/switch/tools/dksh_bake.py`: the host-side baker. Rewrites Vulkan GLSL (flattened bindings,
  push constants to std140 at slot 14, 460 builtins, `#version 460`), runs `uam` per stage, validates the
  DKSH header, and returns the per-shader slot map. Verified against the real blit vertex shader from the
  runtime log plus a descriptor-set fragment shader.

### Remaining

1. `RenderingShaderContainerDeko3D::_set_code_from_source()` + a hook so
   `ShaderBakerExportPlugin` (editor/export/shader_baker) can hand the *GLSL sources* to it. The baker
   currently only offers SPIR-V, which cannot become DKSH: reflection still comes from SPIR-V via
   spirv-reflect, then the code is produced by `uam` from the sources.
2. `ShaderBakerExportPluginPlatform` implementation for Switch (matches driver `deko3d`) registered by the
   Switch export plugin, so exports bake the engine's shaders and the project's into the `.pck`.
3. Runtime: make sure `ShaderRD` finds the baked cache inside the `.pck` (it already supports
   `shader_cache_res_dir`; the export writes `shader_baker/<platform>/<driver>`).
4. The two P1.5 items that the rewriter still has to do: skip `EXPLICIT_FP16` variants and map
   specialization constants to the reserved UBO slot (15).

### P5: the baker hook

`RenderingShaderContainer` grew a source-baking hook, so a driver whose toolchain cannot consume SPIR-V can
still use Godot's export-time shader baker:

```
virtual bool _bakes_from_source() const;                                   // default false
virtual bool _set_code_from_source(name, const Vector<String> &sources);    // default false
```

`editor/export/shader_baker` now does: compile GLSL -> SPIR-V (glslang, host side) -> `set_code_from_spirv()`
(reflection via spirv-reflect) -> then, if `bakes_from_source()`, `set_code_from_source()` for the native
code. `RenderingShaderContainerDeko3D` reports `true` and returns success from `_set_code_from_spirv()`
without code, deferring the actual shader to `uam`.

`_set_code_from_source()` itself is still a stub: it has to write the sources to a temp file, run
`platform/switch/tools/dksh_bake.py` (which already performs the GLSL rewrites and drives `uam`), and read
the `.dksh` payloads back into `shaders[i].code_compressed_bytes`. That plus the
`ShaderBakerExportPluginPlatform` registration is all that remains before a baked shader can reach the
device; both are export-host-only code paths, which is why the Switch templates build clean without them.

### P5: where the Switch baker platform has to live

Verified by exporting from the Windows editor: `--export-pack "Nintendo Switch"` works, and no
`shader_baker` entries appear in the `.pck` (the baker has no deko3d platform registered, so it skips).

`platform/switch/export/` **is** compiled into editor builds regardless of host platform: the exporter is
registered from the generated `editor/export/register_exporters.gen.cpp`, which calls
`register_switch_exporter()`. So a `ShaderBakerExportPluginPlatform` for deko3d belongs in
`platform/switch/export/` and must be registered from `register_switch_exporter()` under `TOOLS_ENABLED` -
**not** behind `DEKO3D_ENABLED`, because editor builds are Windows/macOS/Linux and that macro is only set
for `platform=switch`. Its `matches_driver()` compares against `"deko3d"`, which is what the export preset
stores in `rendering/rendering_device/driver`.

Remaining work, in order:

1. `RenderingShaderContainerDeko3D::_set_code_from_source()`: write the stage sources to a temp dir, run
   `platform/switch/tools/dksh_bake.py` on them (single invocation, manifest-driven), and store the
   returned `.dksh` bytes in `shaders[i].code_compressed_bytes` with no compression flag.
2. `ShaderBakerExportPluginPlatformDeko3D` in `platform/switch/export/`, registered from
   `register_switch_exporter()`; `create_shader_container_format()` returns a
   `RenderingShaderContainerFormatDeko3D`.
3. Verify with the export command that produced today's `.pck`:
   `godot.windows.editor.x86_64.console.exe --headless --path <project> --export-pack "Nintendo Switch" <abs path>.pck`
   - a correct result contains `shader_baker/switch/deko3d/...` entries whose payloads start with `GRSC`
     and whose stage payloads start with `DKSH`.
4. Then the console stops needing glslang, `ShaderRD` loads the baked cache from the pack, and P4b
   (descriptor sets + draws) becomes verifiable.

---

## 19. P5: the bake pipeline works

`--export-pack "Nintendo Switch"` from the Windows editor now produces a `.pck` containing the baked shader
cache: **193 `UDEK` containers holding 263 `DKSH` stage payloads** (1.0 MB). The runtime side was already
correct (`ShaderRD` looks in `shader_cache_res_dir`), so the console no longer needs glslang.

### Wiring that had to exist (each one blocked the pipeline silently)

1. Switch export plugin must advertise the `shader_baker` preset feature - `ShaderBakerExportPlugin::_is_active()`
   requires it, and nothing platform-specific adds it automatically.
2. `ShaderBakerExportPluginPlatformDeko3D` lives in `editor/shader/shader_baker/` next to the Vulkan/D3D12/Metal
   ones and is registered in `editor_node.cpp`. Registering it from `register_switch_exporter()` was wrong: that
   runs *before* the editor creates the baker plugin, so `add_platform()` found nothing to add. It is also added
   to that folder's `SCsub`, but ungated by the host renderer (the other three are gated on `env["vulkan"]` etc.).
   The container (`drivers/deko3d/rendering_shader_container_deko3d.cpp`) has no deko3d dependency, so
   `editor/SCsub` compiles it into editor builds when the switch exporter is present.
3. `_set_code_from_spirv()` must still populate `shaders` from `p_shader.shader_stages` (as Vulkan's does),
   otherwise there is nothing for `_set_code_from_source()` to match baked payloads against.
4. Parallel bake threads need unique temp file names (shader name + atomic counter).

### Source rewriting (`tools/dksh_bake.py`)

Applied in this order: `#version 460`, `gl_VertexID`/`gl_InstanceID`, strip `GL_EXT_shader_*` extension
directives, move memory qualifiers before `buffer`, merge separate samplers, flatten descriptor sets,
specialization constants (dropped, defaults baked), push constants to std140 slot 14.

Merging samplers is the big one: Godot's Vulkan GLSL declares `uniform texture2D` + `uniform sampler` and
combines them at use sites with `sampler2D(tex, smp)`. The OpenGL frontend only knows combined samplers, so
declarations are converted, constructors collapsed to the texture name, and unreferenced `uniform sampler`
objects removed. Function parameters are rewritten only inside parameter lists (`texture2D` -> `sampler2D`,
bare `sampler` -> `int`), because a blanket token replacement corrupts constructors and macros.

### Still failing (141 stage bakes)

| Feature | Shaders | Notes |
|---|---|---|
| Subgroup operations | ClusterRender/ClusterDebug | No equivalent in `uam`'s GLSL. Clustered rendering is core to `mobile`. |
| FP16 explicit arithmetic types | FsrUpscale (FSR2 set) | The `EXPLICIT_FP16` variants predicted in P1.5; skip these variants instead. |
| VRS | VrsShaderRD | Unsupported hardware feature; should be skipped. |
| Opaque type in expression | VolumetricFogProcess | `texture(sampler2D, vec3)` after merging - one case left to trace. |

### Known limitation to carry into P4b

The driver does not yet consume the `texture -> sampler` pairs or the `(set,binding) -> flat slot` map that
`flatten()` computes: `_set_code_from_source()` throws the returned map away. Combined samplers mean the
driver must bind the paired sampler at the texture's slot, so the map has to be stored in the container and
used by `uniform_set_create()`.

---

## 20. The start-up GPU fault: `DkCopyBuf.rowLength`

This one cost the most time, so it is worth recording precisely.

**Symptom**: the first submit of every run (the engine's texture uploads) put the queue into an error
state, reported later as `dkFenceWait: Queue entered error state … GPU timeout`, after which all GPU work
was dropped. Nothing in the message named the offending command.

**Cause**: `DkCopyBuf.rowLength` is a **byte pitch**, passed directly to the copy engine's `Pitch` input register.
The copy engine rejects a narrow source pitch: a 4-byte row faults, while 16 bytes copies correctly. The
engine's staging pitch is now stepped to 64 bytes. The driver originally divided that byte pitch by the
pixel size again; the final fix forwards `region.row_pitch` unchanged and supplies the region height.

**How it was found**: a driver-side self-test (`--switch-copy-selftest`) that built an image, a buffer and a
command list by hand and ran each variant on its own queue — a faulted queue stays faulted, so variants must
not share one. Variant 0 (`rowLength = 4`) failed, variant 1 (`rowLength = 16`) passed. Note that a failing
variant kills the process (Atmosphere on GPU timeout), so a matrix of cases cannot be measured in one run;
only cases expected to pass can be batched.

**Ruled out along the way** (all innocent, and each cost a round trip): 3D-image uploads,
`DkImageFlags_Usage2DEngine` gating, image memory alignment, batch size, and the submit/fence path. Two of
them produced real fixes that happen to be unrelated to this bug: the 2D-engine flag is now set for every
non-3D image, and image memory starts at the layout's alignment instead of at offset 0.

**Lesson**: deko3d reports a bad copy as a queue-wide GPU timeout minutes later. Bisecting from the driver
with its own queues is far cheaper than bisecting through the renderer's bring-up.

Still outstanding after this fix: `dkSwapchainCreate: initialization failure` on resize, 3D texture uploads
(the 2D engine cannot write 3D images; they need a compute copy), and four unbaked `SceneForwardMobile`
variants (shadow-sampler typing in the GLSL rewriter).

## 21. P4b: descriptor sets, and the cost of uninitialized state

P4b landed: the baker emits a flat `(set, binding) -> slot` map and `texture -> sampler`
pairs, the container serializes them in its footer, and the driver writes
`DkImageDescriptor`/`DkSamplerDescriptor` arrays and binds UBO/SSBO at the flat slots.
Draws are issued and frames loop (hundreds of frames, ~600 draws each).

Getting a frame to contain pixels took far longer than the feature, and every failure was
a *single missing field or flag* rather than a design problem. In the order they were
found:

| # | Bug | Symptom |
|---|---|---|
| 1 | `shader_create_from_container` never copied `binding_layout` out of the container | every flat-slot lookup failed; no texture or sampler ever bound |
| 2 | `UNIFORM_TYPE_SAMPLER_WITH_TEXTURE` fell through `default:` | the composite's only texture never got a descriptor |
| 3 | `UNIFORM_BUFFER_DYNAMIC`/`STORAGE_BUFFER_DYNAMIC` never bound | dynamic UBOs silently did nothing |
| 4 | vertex/index/copy paths ignored the dynamic ring slice | draws read an unwritten slice of a per-frame ring |
| 5 | `command_bind_push_constants` was a stub | vertex-less full-screen quads had no transform |
| 6 | the baker rewrote `layout(push_constant, std430)` to `std140` | every member after the first `vec2` moved |
| 7 | `DkVtxAttribState state;` left reserved bit 5 uninitialized | GPU method error at `VertexAttribState` (`0x458`) |
| 8 | uniform buffers bound at 16-byte alignment | `checkBuffers` rejects; needs `DK_UNIFORM_BUF_ALIGNMENT` (256) |
| 9 | attributes appended in list order, not at their `location` | `canvas.glsl` declares 0, 3, 4, 6, 7, 10, 11 sparsely |
| 10 | `VertexAttributeBindingsMap::frequency` ignored (`divisor` always 0) | instanced `InstanceData` fetched as per-vertex |
| 11 | sub-mip uploads honored the engine's `rowLength` | deko3d hangs the queue (§20's rule again) |
| 12 | `R32G32B32A32_UINT`/`SINT` and the 32- and 16-bit integer vertex formats unmapped | `uvec4` attributes fell to `default:` as Float |
| 13 | `nwindowSetTransform(FLIP_V)` | mirrored every frame; the renderer's orientation was already correct |
| 14 | texture memory lacked `DkMemBlockFlags_CpuUncached` | the copy engine could write and read the image, the texture unit sampled black |
| 15 | descriptor arrays were bound without `dkCmdBufBindTextures` resource handles | every shader sampled transparent black despite valid descriptors; adding `dkMakeTextureHandle(slot, slot)` made the canvas rectangle visible |
| 16 | both deko3d acquire entry points dequeue without waiting for buffer availability | `failed to dequeue buffer` once rendering outruns the compositor; use libnx's blocking acquire (`nwindowDequeueBuffer` with a null fence) |
| 17 | texture uploads divided Godot's byte pitch by bytes-per-pixel | `ColorRect` sampled row-pattern garbage; `rowLength` is bytes and now receives `region.row_pitch` unchanged |
| 18 | global `DkBlitFlag_FlipY` on uploads | fixed the splash but corrupted the white texture and inverted canvas textures; only the splash blit's source rectangle is flipped |
| 19 | one mutable descriptor table and push-constant slot per command buffer | a later draw replaced an earlier draw's resources before the GPU ran; tables/constants are now versioned per draw |

### Rules that cost the most time

- **Zero-initialise every deko3d state struct.** Several carry reserved bits that the GPU
  validates (`DkVtxAttribState` bit 5). `DkVtxAttribState state = {};` is not optional.
- **deko3d reports argument errors as queue-wide failures**, never at the call site: a
  `GPU timeout` at a later barrier, or a `GPU method error (irq 0x00100000)` with
  `[subchannel:method] = value`. Decoding that pair (`engine_3d.def`) names the call.
- **A `switch` on an engine enum must warn in `default:`.** Three of the fourteen bugs were
  silent fallthroughs (`SAMPLER_WITH_TEXTURE`, the integer vertex formats, and the
  dynamic buffer types).
- **`WARN_PRINT_ONCE` hides a class of failures behind one line.** It cost several rounds.
- **Instruments must be verified before their result is trusted**: a print placed before its
  fields were assigned, a budget exhausted early, a readback into uninitialized memory
  (which happily reported shader text as image contents), a `vformat` `%p` that silently
  errored, and a probe drawn *over* the content it was meant to observe. Four rounds were
  lost to these.
- **`vformat` has no `%p`** — use `%x` with an integer cast.

### Where it stands

Working and verified on hardware: device/queue, buffers (including the dynamic ring),
textures, samplers, descriptor sets with the flat slot map, push constants as std430
storage blocks, instanced vertex attributes at their `location`, render passes, viewport,
scissor, blend and colour-write state, shader baking end to end, presentation with the
correct orientation, and the boot logo plus the clear colour. A `ColorRect` now reaches the screen
through the engine's real canvas shader; the missing resource-handle bind was bug 15. Blocking native
acquire also fixed the compositor starvation: sustained presentation and Plus-to-quit are verified.
The smoke project's red `ColorRect` is solid, and its default-white texture reads back as sixteen
`ffffffff` texels. Its asymmetric texture has the correct orientation (red/green above blue/yellow),
and the boot splash is upright. Canvas correctness for these paths is verified. The latest run presented
800 frames, reached frame 900, and exited through Plus with code 0.

Still broken:

1. **~40 shader variants are missing from the `.pck`** (`variant_stages.is_empty()` at
   runtime), so some passes draw nothing. Whole passes are skipped by `ShaderRD`'s gap
   tolerance.
2. **3D texture uploads work** (verified; see §23). Only the 2D-engine/blit path is unavailable for 3D,
   which is correct: plain copies use the copy engine.
3. **The debug prints must come out** once the remaining renderer work is done.
   They found bugs 1–19 but are scaffolding, not product.

### Reference port

`/c/Development/godot/godot-platform-switch` (MIT, Godot 4.7.2) reaches the GPU through
Mesa NVK, so its rendering is not applicable. Its `platform-overlay/` is directly useful
for the parts we have not written: `audio_driver_switch.cpp` (293 lines, a complete
`audren` AudioDriver with an `audout` fallback), `joypad_switch.cpp` (`hid` + the Godot
`JoyButton` map), and touch/swkbd handling in `display_server_switch.cpp`. P7 should port
those rather than write them from scratch.

## 22. `platform/switch/debug_tools/`

Local test material lives in this gitignored folder beside the code, so the branch tracks the
port alone. The closed-loop tool itself is tracked, in `platform/switch/tools/sw` + `sw.py`
(README: "Testing on hardware"); its local state lives here.

```
sw.json          the console address, Sphaira's title ID and project profiles (`sw init`)
scenarios/       scripted runs for `sw run` (bisect.sw: the Oberon X bisect scene)
smoke/           a minimal Godot project to validate the renderer
probe/           GLSL used by the (now removed) canvas diagnostic probes
shader_spike.py  the P1.5 shader-feasibility spike
spv2glsl.cpp     ditto
```

### Closed loop

Nobody has to hold the console. Three things on it make that work:

- **sys-botbase** (sysmodule `430000000000000B`, TCP 6000): virtual Pro Controller buttons and
  sticks, touch, a JPEG of the screen in about 0.25 s, and the running title ID.
- **Sphaira's nxlink**: `nxlink -s` sends the `.nro`, starts it and streams its output to the
  PC. `-p` is relative to `sdmc:/switch/`, and the file stays there, so the game can also be
  started by hand.
- **Sphaira's FTP**: the `.pck`, the game's `logs/` and `/atmosphere/crash_reports/`.

The tool sees three states: `home` (no application: the HOME menu or the "software was closed"
dialog after a crash), `menu` (the Sphaira shortcut runs and FTP answers) and `app` (an
application runs without FTP: our game, which hbloader runs inside Sphaira's application, or
Sphaira with FTP off). Recovery from anything is: A until Sphaira is back (it dismisses the
error dialog, then starts the HOME menu's first tile, Sphaira's shortcut), HOME held 250 ms,
then X and A to close a hung application.

Behavior worth knowing:

- Sphaira comes back with FTP **off** after a launched `.nro` returns to it; `sw` turns it on
  through Sphaira's menu, after waiting long enough not to toggle a server that is starting.
- A GPU error shows the system's error dialog and leaves no crash report; a CPU crash
  (including one during exit) leaves an Atmosphere report, which `sw` symbolizes with
  `aarch64-none-elf-addr2line` against the ELF in `bin/` (and warns when its build stamp
  differs).
- A 50 ms HOME click is not always seen; X and A then reach the application instead.

Typical loop:

    sw=platform/switch/tools/sw
    $sw build                          # template_release (clears the generated module files first)
    $sw export oxbisect --clean        # --clean after baker changes
    $sw run bisect.sw --project oxbisect -- --switch-gpu-breadcrumbs
    $sw last                           # outcome, markers, problems, symbolized crash reports

Ad hoc: `$sw state`, `$sw shot`, `$sw click A`, `$sw hold ZR 800`, `$sw stick L 0 1`,
`$sw touch 640 360`, `$sw drag ...`, `$sw ls /switch/oberonx`, `$sw pull`, `$sw kill`,
`$sw recover`. Each run keeps `nxlink.log` (live output), `steps.txt`, screenshots, `device/`
and `crash_reports/` in `bin/sw/runs/<time>-<project>/`, with `summary.txt` on top.

`smoke/README.md` documents exporting the test project; the short version is that the
export **must** run with `--rendering-method mobile`, because the baker bakes whatever the
*editor's* renderer instantiates and `forward_plus` silently produces the wrong shader set.
It also needs `python` on PATH — without it the baker does not run and the `.pck` comes out
a few KB instead of four megabytes.

## 23. A black screen that was neither the driver nor the pck

After enabling 3D texture uploads, the boot splash and the whole canvas went black while the
queue reported `queue error: 0`, and the log filled with `Parameter "shader" is null`.
Reverting the uploads did not help, which ruled the driver out.

The real cause: **`GODOT_VERSION_HASH` feeds every shader group hash**. A commit had landed at
18:24 (`9dde069d03`) and the editor binary still predated it, so the bake ran under the old
hash while the freshly built template computed the new one. Every lookup missed:

```
baked:   CanvasShaderRD/06bc212d.../....deko3d.cache
runtime: CanvasShaderRD/2133bc6c...
```

The template then tried to compile GLSL at runtime, which deko3d cannot do, so the shaders were
invalid, pipelines were null and nothing drew. Rebuilding the editor and re-exporting fixed it:
the pck's group hashes became `2133bc6c...` and `12ecdfd7...`, exactly what the runtime asks for.

**Rule**: the editor and the template must be built from the same commit. After any commit,
rebuild the editor **before** exporting, or the `.pck` holds shaders for a hash nothing computes
any more. Cheap check before deploying: compare the pck's `ShaderRD/<hash>` groups with the
runtime's `Shader cache miss` lines.

**Consequence**: the "3D copies corrupt GPU memory" conclusion drawn from these runs was wrong.
The black screens were this hash mismatch, and the crash was a null pipeline reached with
missing shaders. 3D uploads are measured separately instead.

Two instrument mistakes from the same session, and both were the same mistake:

- the first 3D readback ran **before** the upload submissions, so it printed uninitialized
  image memory (`0x32`) that looked like corrupt data;
- the second was scheduled after **slice 0**, so slices 1-3 legitimately held garbage and
  looked like a driver bug.

A readback must be gated on the *last* write it observes and on the fence covering it.

## 24. 3D texture uploads, verified

The copy path was right all along; the *test* was wrong. `ImageTexture3D.create()` binds as
`create(format, width, height, depth, use_mipmaps, data)` — **format first** — and the smoke
project passed `8, 8, 8, false, FORMAT_RGBA8, slices`, so `validate_3d_image()` rejected every
volume with `Image format mismatch` and nothing ever reached the driver. Three hardware runs
were spent on a GDScript argument-order bug.

What finally proved the path, in one run:

```
SMOKE: 8x8x8 volume created 8x8x8
Switch: 3D texture readback [ff0000ff x32 00ff00ff x8]
```

32 groups of `ff0000ff` is one 256-byte slice of red, then green starts: slice 0 and slice 1
carry exactly the authored colors. Eight per-slice copies were issued
(`upload ... type=2 mip=0 rect=(0,0,z 8x8x1)`), `queue error: 0`, and the app exited cleanly.

Verified facts about the path:

- the copy engine writes 3D images per slice; `DkImageRect.z` is honored, so no compute copy
  and no `DkImageFlags_Usage2DEngine` (invalid for 3D) are needed;
- `DkCopyBuf.rowLength` is a byte pitch and `imageHeight` is the region height, as for 2D;
- the destination view must not carry `layerOffset`/`layerCount` for 3D (deko3d rejects it).

**Rule**: when a texture never appears in the upload trace, suspect the *creation* call before the
driver. A rejected resource is silent unless you check `get_width()/get_depth()` after creating it.

## 25. First real-project run (Last Pod Home)

The real project (`C:\LastPodHome\game`, mobile + `driver.switch=deko3d`) was exported and
run. Two findings, one fix:

- **Fatal bug found and fixed**: a depth-only render pass (the 2048x2048 shadow map) called
  `dkCmdBufBindRenderTarget(nullptr, depth)`, and deko3d's single-target helper always passes
  an array of length 1, so it died with `view must not be null`. Colour targets are now
  collected by attachment index and bound with `dkCmdBufBindRenderTargets(..., 0, depth)`
  when a pass has none. `command_clear_depth_stencil_texture` had the same defect.
- **Still not runnable**: `SceneShaderForwardMobile` creates one `shader.version_create()` per
  distinct generated material code (`scene_shader_forward_mobile.cpp:187`). The bake only sees
  versions that exist while the editor has the project loaded, so three material-shader
  versions used by the real scene were never baked. At runtime those fall back to
  `shader_compile_spirv_from_source`, which deko3d cannot do, so the pipelines are null and
  the draws are skipped (341 warnings). Visually: splash fine, stray pixels, a white
  background and an unreadable label, then an apparent hang (the log itself shows a clean
  Plus-exit with code 0, so it is a stall, not a fault).

**Next milestone for real projects**: make the baker instantiate every material shader in the
project at export time, so all versions exist when `_customize_shader_version` runs. Until then
the smoke project remains the debugging target; the real-project pack is kept at
`bin/lph/last-pod-home.pck`.

## 26. Baking material shader versions, and the end of the debug traces

`SceneShaderForwardMobile` creates one shader version per distinct generated material code, not
one per shader group. The baker only saw versions that already existed when its hooks ran, so
materials that are embedded in scenes - and shaders reached only from scripts - produced no cache
entry and fell back to a runtime compile that deko3d cannot do.

`_customize_resource()` covers materials that are exported as their own resource, which misses
both of the above. The fix is a sweep at the end of the resource phase: `_end_customize_resources()`
now walks every shader the editor compiled during the export (`MaterialStorage::shader_get_owned_list()`,
a new accessor) and bakes each version it finds. Last Pod Home went from 49 to 121 cache files,
and two of the three versions that used to miss now bake.

The debug scaffolding from the bug hunt (§21) is gone: the call trace, `_record_op`, the copy
self-test and its `--switch-copy-selftest` hook, the submit/present/frame prints and every
per-site trace budget. Errors and warnings stay.

**Build hazard**: `modules/modules_enabled.gen.h` and `modules/register_module_types.gen.cpp`
are generated into the source tree and are shared by every platform. Building the Windows editor
first leaves the editor's module set (betsy, raycast, openxr, upnp, webxr, xatlas_unwrap,
objectdb_profiler, lightmapper_rd, camera, cvtt) in place, and the Switch template then links
against modules that were never compiled for it (`undefined reference to initialize_betsy_module`).
Delete both files (and `bin/obj/modules/register_module_types.gen.*.o`) whenever the target changes.

## 27. The heap corruption behind every "silent" crash

Every crash of the real project was a CPU Data Abort in newlib's allocator (`_malloc_r`/`_free_r`),
reported by Atmosphère in `sdmc:/atmosphere/crash_reports/` and symbolized with a `debug_symbols=yes`
ELF (code layout is identical with and without symbols). The allocator was the victim each time; two
separate bugs corrupted it.

- **Double construction and destruction of every driver object.** `PagedAllocator::alloc()` already
  placement-constructs and `free()` already runs the destructor; the driver did both again
  (`memnew_placement(x, XInfo)` after `alloc()`, `x->~XInfo()` before `free()`). Every `LocalVector`
  inside a freed object was released twice. Smoke never freed uniform sets or textures mid-run, so it
  never tripped. Found by heap-walk checkpoints at the entry of each driver free function: the check
  after `uniform_set_free` hung inside `malloc` on a cycled free list. All 28 sites removed.
- **deko3d tile-height mismatch for short images (heights 6-8 rows, small 3D depths).** The layout
  picks a tile height from 1.5x the height, then shrinks it to fit each level when sizing storage,
  but image views (copies, blits, render targets) only shrink it for `mipLevelOffset != 0`. Mip 0
  of an 800x6 RGBA8 texture was copied with 2-GOB tiles into 1-GOB storage: ~51 KB written into a
  25.6 KB image. Found by guard pages after every block. Worked around in `texture_create` by
  passing the already-shrunk size with `DkImageFlags_CustomTileSize`, so every path agrees.

Also fixed on the way: `submit_count` was never incremented after the trace removal (every deferred
free was retained: 2 buffers leaked per frame until `dkMemBlockCreate` failed); deferred frees drain
the queue before destroying; command/push/descriptor arenas are deferred; `fence_wait` no longer
reports success on a timeout; uploads and image copies are clipped to their mips; dynamic buffer
slices are 256-byte aligned (UBO binds); command buffers grow through `cbAddMem`; depth-only passes
bind zero colour targets.

Debugging lessons: check `atmosphere/crash_reports` first; keep an ELF with symbols for every flashed
build; instrumentation that allocates or slows frames moves heap corruption around instead of
exposing it, so put the check where it walks the allocator and log the checkpoint before it.

## 28. Last Pod Home renders correctly: the rendering fixes behind it

Found by reading pixels back per render pass (a 3x3 grid per pass, compared against a PC reference
rendered with `--write-movie` from the same project under the mobile renderer), then by GPU timestamps.

- **Exit crash in the homebrew loader (2001-0106)**: `DisplayServerSwitch` had no destructor, so the
  rendering device, the context and every memblock were still mapped at exit. Now torn down; the
  driver's destructor also releases its deferred frees.
- **Tonemap sampled Godot's default white texture**: the baker classified `uniform SAMPLER_FORMAT x;`
  (a macro type) as a uniform buffer, so texture slots were handed out twice and `glow_map` (bound to
  the white default) landed on `source_color`. Type macros are now expanded before classification.
- **Specialization constants were never implemented**: the baker dropped them to their defaults
  (tonemap fell through to AgX, scene features all off). They now read a std140 block at slot 15 the
  driver fills per pipeline, with a set-mask so unset constants keep their declared defaults.
- **Every render pass flipped Y**: the installed deko3d (libnx 4.12) maps clip-space +Y up with an
  upper-left origin, Godot assumes Vulkan's +Y down. Newer deko3d has `DkDeviceFlags_YAxisPointsDown`;
  a negative-height viewport breaks deko3d's viewport clip rect. The baker wraps every vertex shader's
  `main` and negates `gl_Position.y`. Flipped winding had culled the floor, flipped shadow maps had put
  most of the scene in shadow. The splash's Switch-only blit flip is gone.
- **Viewport/scissor reset before every indexed draw** drew each shadow-atlas region over the whole atlas.
- **Shadow compare emulation used LESS_OR_EQUAL**; Godot's shadow samplers are `COMPARE_OP_GREATER`
  (reversed Z). Hardware compare is disabled on samplers since the shader compares.
- **Render passes**: only the current subpass's colour/depth references are bound, clears go per
  attachment with a full-frame scissor, MSAA is resolved per subpass, `command_next_render_subpass`
  exists. Image types now follow the texture (2DMS/2DMSArray/2DArray/CubemapArray/1DArray: a plain 2D
  type keeps one layer and one sample). Slices bind at their base mip/layer as render targets;
  `RenderingDevice` already passes absolute subresources for copies and clears. Sampled descriptors
  expose all mips and layers.
- **deko3d tile-height mismatch** (short images) and **double construction/destruction** of every
  `PagedAllocator` object: see §27.
- **Uninitialized render targets** showed junk for a frame after the splash: new textures are zeroed.
- **Descriptors**: one image pool per command buffer and one global, deduplicated sampler pool, bound
  once per recording; per-draw full barriers are gone. Frees are gated on per-submission fences.
- **Triple-buffered swapchain** (libnx supports it; the "must be 2" note was wrong).

Performance (handheld): GPU timestamps tick at 614.4 MHz (`ticks * 625 / 384`). Desktop defaults
(soft shadows, 0.77 scale) cost ~56 ms of GPU per frame (12-15 fps). With
`soft_shadow_filter_quality.switch=0` and a Switch-only `scaling_3d_scale = 0.5` the game holds 30 fps
(GPU ~30 ms: 3D pass 19.5 ms at 640x360, ~9.5 ms of full-resolution tonemap/canvas/blit). The `mobile`
feature tag must not be declared: several `.mobile` overrides change generated shader code, which the
editor bakes without them, so the console would ask for shaders that were never baked.

Open: shader-side GPU cost (fp16, runtime spec-constant branches, hardware shadow compare), the
1280x720 post/canvas chain, and the timing instrumentation (to be gated or removed).

## 29. Performance: light data in uniform buffers, the system's resolution, results

- **Read-only light/probe/decal arrays become uniform buffers.** The compiler turns storage-buffer reads
  into uncached global loads; uniform buffers go through the constant cache. `dksh_bake.py` promotes the
  `OmniLights`, `SpotLights`, `AreaLights`, `ReflectionProbeData` and `Decals` blocks when std140 lays
  them out exactly as std430 (computed, with scalar `pad[N]` arrays rewritten to vectors only when both
  layouts stay identical), sized to 64 KiB (292 lights per type: Godot refills these arrays with the
  culled, visible entries every frame). The slot carries `PROMOTED_SLOT_FLAG` (0x10000) so the driver
  binds the storage buffer as a uniform buffer; the container format is unchanged. Large arrays (global
  shader parameters, instance data) stay storage buffers. 3D pass docked 1080p: 17.4 -> 13.4 ms.
- **The render resolution follows the system** (`appletGetDefaultDisplayResolution`: dock and, docked,
  the TV output setting), polled every 30 frames. A change sets the surface size (the driver's acquire
  then reports `resize_required`, `swap_chain_resize` sets the native window dimensions) and calls the
  engine's rect-changed callback. Previously 1920x1080 docked was hard-coded, and the boot presenter was
  silently re-created (a second, idle deko3d device) right after the renderer took the window.
- **Measured (Last Pod Home, scale 0.5, hard shadows)**: docked 1080p 23 ms GPU (30 fps), docked 720p
  11.2 ms (60 fps), docked 480p 5.3 ms (60 fps), handheld 720p 30 fps (lower GPU clock).
- **`--switch-gpu-timing`** (add it to `args.txt`) turns on GPU timestamps per command buffer and render
  pass, reported every 120 frames. Off by default; timestamps tick at 614.4 MHz.

Open: 1080p docked and handheld at 60 fps (full-resolution tonemap/canvas/blit chain, shader-side cost:
fp16, runtime spec-constant branches, hardware shadow compare); the two `TonemapMobile` SUBPASS
variants; audio/input (P7).

## 30. P7 input/audio, and the "enemy crash" (uam reserves no CRS stack for graphics shaders)

- **P7 done**: `joypad_switch.{h,cpp}` (8 pads, positional mapping, ZL/ZR as trigger axes, events only on
  change), touch in `DisplayServerSwitch::_process_touch` (panel 1280x720 scaled to the render size),
  `audio_driver_switch.{h,cpp}` (audren 48 kHz stereo, 3x1024 frames, mixed on its own thread at 0x2B),
  focus handling in `OS_Switch::_set_focus` (window/main-loop focus events, audio silenced, held buttons
  released). libnx stays behind `switch_glue`. Plus is Start; Plus + Minus quits. Not done: swkbd, rumble.
- **Splash hang ("gpu channel kickoff failed")**: a full invalidating barrier after every upload region
  (Godot splits uploads into 64x64 regions) made a submission the channel refused. Uploads now set
  `upload_barrier_pending`; one barrier goes before the next reader (pipeline barrier, render pass, dispatch,
  copy from a texture, end of the command buffer).
- **Texture views**: swizzles (`TextureView::swizzle_*`) and view formats were ignored; fonts (RG stored,
  read RRRG) drew opaque red boxes. `_texture_apply_view` fills `DkImageView::swizzle` (sampled views) and
  `format` (all views). `shader_destroy_modules` is a no-op: a deko3d pipeline uses the shader's code memory.
- **The crash**: GPU page fault at a wild, repeatable address in the main scene pass, only with lit
  objects inside a light's range, view-dependent. Fault info `0xd03` = VA-limit violation by the GPC
  constant/instruction cache: a wild program counter. `uam` sets the shader header's CRS (call/reconvergence
  stack) size to 0 for every graphics stage (`crs_sz = compute ? 0x800 : 0; // TODO`), so deep divergence in
  Godot's light loop overflows the on-chip stack with nowhere to spill. `dksh_bake.reserve_crs_stack` patches
  each graphics DKSH: SPH CommonWord3 CRS size 0x800, DoesLoadOrStore, and `per_warp_scratch_sz` += 0x800
  (the queue reserves 64 KiB per warp). Confirmed on hardware.
- **Diagnostics kept**: `--switch-gpu-breadcrumbs` (opt-in pass/draw markers; on a fault, the pass and draw
  that never finished, with its push constants and buffers), the GPU fault report naming the memblock nearest
  the address (`_report_gpu_fault`, always on, printed only after a fault), and upload/readback bounds checks
  against the staging buffer. The investigation-only pieces (per-submission counters, per-pipeline first-use
  log, descriptor checker) were removed.

## 31. Diagnostics policy

Tracing and diagnostics stay in the port permanently, behind opt-in flags; clean-ups never remove them. Every
Godot rebase will break something, and a flag that names the failing pass, draw, dispatch or copy beats rounds of
trial and error. Current flags (put them in `<app dir>/args.txt`):

- `--switch-gpu-breadcrumbs`: GPU markers around every render pass, draw, compute dispatch, copy, clear and
  barrier (the latter only outside render passes, with the textures they touch). On a GPU fault or timeout the
  log lists the last submissions and marks what started and never finished.
- `--switch-gpu-timing`: per-pass GPU timestamps, reported every 120 frames.
- `--verbose`: engine verbose output.
- Always on, printed only when something goes wrong: the GPU fault report (`_report_gpu_fault`, memblock nearest
  the faulting address and who created it), upload/readback bounds checks, deko3d's own error callback.
- `--switch-gpu-serialize[=draw|compute|after-compute|pass][:BLDIS]`: waits before every draw and dispatch (or
  only draws, dispatches, after dispatches, at pass starts); the letters pick the barrier (`B` full, `F` fragments,
  `P` primitives) and the invalidations (`L` L2, `D` descriptors, `I` image, `S` shader), all by default.
  `--switch-gpu-serialize-shader=A,B`, `-size=MIN-MAX` (framebuffer width) and `-draw=A-B` (draw index in the pass)
  narrow which draws wait. This is how the draw-barrier below was found.
- `--switch-trace-draws`: one log line per draw (pass, index, shader, target, geometry, push constants and the
  start of each bound storage buffer), for the passes `-size` selects.
- `--switch-gpu-timing-passes=N`: how many passes the timing report lists (0: all, in frame order); each pass is
  labeled with the shader families it drew.
- `--switch-gpu-breadcrumbs=lite`: breadcrumbs without their fragment barriers.
- `--switch-no-draw-barrier`: removes the per-draw barrier (for A/B measurements only).
- `--switch-debug-skip-shader=A,B`: skip draws and dispatches whose shader name contains A or B.
- `--switch-debug-bind-only=A,B`: matching dispatches bind everything but do not launch (separates "the
  bindings fault" from "the shader faults").
- `--switch-debug-compute-texture-override`, `--switch-scratch-per-warp=N`: experiment switches for compute
  textures and the queue's scratch size.
- Baker (environment): `GODOT_SWITCH_GRAPHICS_CRS_SIZE`, `GODOT_SWITCH_COMPUTE_CRS_SIZE` (CRS patching), and
  `GODOT_SWITCH_GLSL_PATCH=<json>` (text replacements in a shader's flattened GLSL, to bisect a shader that
  misbehaves on hardware by cutting its body short; see §32). The baker also prints a message for every shader
  it cannot make correct (`Switch baker: ...`), which the editor shows as a warning.
- The local deko3d (`switch_deko3d_dir`, default `$DEVKITPRO/deko3d`, branch `godot-switch` from 0.5.0) prints its
  work-buffer layout at queue creation and, after a GPU fault, every compute job's QMD and bindings.

## 32. Oberon X: the particle crash was integer division, and the closed loop

**Symptom**: Oberon X crashed when the level selector's ship (a `GPUParticles3D` trail) appeared: GPU page fault,
info `0x100`/`0x400` (texture-unit/L1 clients), at `0x5_xxxx_xxxx`, i.e. the 36-bit heap base plus a 32-bit
garbage offset, varying from build to build. A second, intermittent fault in a lit-ship scene (`0xd03`) has not
recurred since the CRS fix was re-baked and may have been the same family.

**Dead ends** (each cost a deploy cycle, all ruled out): queue scratch size and layout (doubling the scratch
allocation in the local deko3d, reverted), graphics/compute CRS size, `--switch-gpu-serialize`, descriptor ring
reuse, texture headers and samplers (all valid), the compute QMD cache-invalidate bits (set in the local deko3d,
reverted), uninitialized buffers (now zero-filled anyway), the particle buffers' contents.

**Method**: the closed-loop tool (§22) plus `GODOT_SWITCH_GLSL_PATCH`. Returning at the top of `main()` of
`ParticlesShaderRD` completed; returning before `uint index = ...` completed; returning before the `clear` block
crashed. What lies between is `index`, `frame = particle % params.trail_size` and the first read of
`frame_history.data[frame]`. Forcing `frame = 0` completed, and so did exact float-based helpers.

**Root cause**: `uam` lowers integer division and modulo by a non-constant to floating point ("program uses
non-constant integer division/modulo, which is unsupported by hardware") and the code it produces returns garbage
on the GPU, here a huge `frame`, so the frame-history read landed 3 GiB past the heap. Constant divisors are
fine. 6 of 102 shader families contain such a division (3 used on mobile).

**Fix** (`dksh_bake.py`): `INTEGER_DIVISION_RULES` rewrites the known sites to `dk_udiv`/`dk_umod`/`dk_idiv`
(exact for the small values these shaders use): `ParticlesShaderRD`, `ParticlesCopyShaderRD`,
`LuminanceReduceRasterShaderRD`, `OctmapFilterShaderRD`. A rule that stops matching, and any shader that still makes
`uam` print the warning (SSIL and the SDFGI debug probes today; neither is used on mobile), is reported as
`Switch baker: ...` and shows up as an editor warning, so a Godot update cannot reintroduce this silently.

**Other fixes in this batch**
- `buffer_create` zero-fills the buffer: the engine relies on fresh buffers being zero, deko3d memory is reused.
- Swapchain framebuffers are made once per image and freed with the swapchain (they leaked one per frame), the
  swapchain render pass is freed, and `DisplayServerSwitch` frees its `NativeMenu`.
- `Dependency::~Dependency` unhooks leaked instances in every build (it did so only in debug builds), which fixes
  the crash in `~RendererSceneCull` on exit of projects that leak instances.
- The socket service is reference counted and stopped by its last user; stdout/stderr (the nxlink socket) are
  closed before it stops. Exit used to crash in `fprintf` after `socketExit`.
- `libdeko3d` is built from the local checkout (`switch_deko3d_dir`), with dekotools built from source.

**Closed loop** (§22): `platform/switch/tools/sw` drives the console (sys-botbase, Sphaira's nxlink and FTP),
builds, exports, runs scenarios, collects logs and symbolized crash reports, and recovers after crashes. A
bisect run that took a person several minutes is one command; the bisect above was 12 deploy cycles.

**Verified on hardware**: the bisect scene runs all five variants; Oberon X's menu -> Play (touch) -> level selector
renders with the ship's particle trail; Last Pod Home renders, plays audio and takes the stick, and exits cleanly.

**Still open**: `TonemapMobileShaderRD` variants 2/3 (`input_attachment_index`), Oberon X at 12 FPS in the level
selector (30 in the menu), runtime-created materials/shaders, character animation, the objects Oberon X leaks
at exit (harmless now), swkbd and rumble.

## 33. A barrier before every draw, and where Oberon X's time goes

**The fault**: with breadcrumbs off, Oberon X's level selector crashed the GPU in about two runs out of three
(texture-unit page fault at the heap base plus garbage, once exactly the bit pattern of 1.0f; elsewhere a wild
program counter). The breadcrumbs' per-draw barrier hid it, which is why it never showed while debugging.

**Bisected with the serialize flags** (6 to 10 runs each, the fault rate being 0.6 to 0.7 unfixed): a full barrier
before every draw: 0 faults. Only before dispatches, only after dispatches, only at pass starts or ends, cache
invalidations without a wait, a fragment barrier, or `DkBarrier_Primitives`: no cure (or, for Primitives at one
point, a cure that exposed faults in another scene). The draws that needed it were scene draws in the main pass
after the sky draw.

**The fix**: `_order_draw` records a full barrier before every graphics draw (`--switch-no-draw-barrier` removes
it). 10 of 10 runs of the level selector clean. It costs about 1.6 ms of GPU time per frame on Last Pod Home and
about 2.5 ms on the level selector.

**The mechanism is not pinned down.** The leading suspect: every draw's storage buffer addresses, push constants
and texture handles live in one driver constant buffer that the command stream rewrites before each draw, while a
long-running shader (the full-screen sky) still reads it. deko3d puts a pipeline nop before texture handle updates
and nothing before storage buffer updates; adding one there did not clearly cure it. A cheaper cure (a separate
constant buffer per draw, or push constants as a real uniform buffer) is the thing to try if the barrier's cost matters.
The bisect scene still faults about once in eight runs with or without the barrier: a second, rarer cause.

**Where the time goes** (Oberon X level selector, handheld, GPU at the system's 307 MHz; 64 ms of GPU per frame,
12 FPS; the menu is about 18 ms): main 3D pass at 1280x720 with the sky 16.4 ms, canvas pass 7.4 ms, a second 3D
pass at 972x547 5.3 ms, four tonemap passes about 9 ms, shadow passes (4096 squared and cube) about 10 ms. The UI and
tonemap passes cost far more than their pixel counts suggest; why is unknown. Most of this is Oberon X's own
settings (shadows, glow, tonemap options) tuned for phone GPUs: `.switch` overrides are the lever. Docked runs the
GPU at 768 MHz by default and has not been measured.

**What not to do**: writing the GPU clock through `clkrst` crashed the `pcv` system module (2011-0102), and with it
`ptm` and `Bus`, taking Atmosphere down; a second crash followed in a run that only read clocks and the valid
rates. The cause is unknown and the clock code was removed. Do not touch the clock service from the port without a
reason and a plan for a console that may reboot.

## 34. The `orbydot` fork: upstream policy and the engine-side edits

`orbydot` is the studio's fork of Godot: upstream plus the Switch platform (`platform/switch/`,
`drivers/deko3d/`, the deko3d shader baker) plus anything the studio's projects need that upstream
does not provide. It is not a release branch and does not wait for stable releases: it is rebased
onto the newest upstream commit whenever the studio needs one (`4.8` now, then `4.9-dev` as soon as
upstream opens it, and so on). One branch always on the newest upstream means a change is available
to the PC editor and the console template at the same time.

The update commands are in the README ("Branch and upstream policy"). Two rules come from
experience:

- The editor and the template must be built at the same commit: the exported shaders are keyed by
  that commit, and `sw export` refuses a mismatch (`check_engine_hashes`, §22).
- Re-export with `--clean` after every update and read any `Switch baker:` line in the log. The
  integer-division rules (§32) match specific upstream shader lines and warn when one of them moves.

Nothing in `platform/switch/` or `drivers/deko3d/` has ever conflicted: upstream does not touch them.
A conflict can only come from the edits below. When one happens, keep the behavior described here
and take upstream's surrounding change.

**Build wiring.** `SConstruct` and `drivers/SCsub` add the `deko3d` option (off by default, refused
on every other platform) and the `drivers/deko3d/SCsub` it selects. `editor/SCsub` and
`editor/shader/shader_baker/SCsub` build the deko3d shader baker plugin. `modules/raycast/config.py`
(Embree's SSE2NEON layer does not build for Horizon), `modules/upnp/config.py`
(`if_indextoname()` is missing from newlib) and `modules/websocket/SCsub` (`htonl()` lives in
`<arpa/inet.h>` there) turn off what Horizon cannot build.

**A rendering device with neither framebuffer fetch nor a shader compiler.** The
`API_TRAIT_FRAMEBUFFER_FETCH` trait in `servers/rendering/rendering_device_driver.{h,cpp}` (default
true, so no other driver changes), exposed as `RenderingDevice::has_framebuffer_fetch()`, lets
`renderer_rd/effects/tone_mapper.cpp` and `renderer_rd/forward_mobile/render_forward_mobile.cpp`
skip the tonemap subpass variants and subpass post-processing. `renderer_rd/shader_rd.cpp` disables
a variant that the baked group does not contain instead of failing the whole group, there being no
compiler on the console to fill the gap. `editor/export/shader_baker/shader_baker_export_plugin.{cpp,h}`
sweeps the shaders no exported resource points at (materials built at runtime, shaders only
reachable from scripts), which needs `shader_get_owned_list()` on `renderer_rd/storage_rd/material_storage.{cpp,h}`,
`servers/rendering/storage/material_storage.h`, `drivers/gles3/storage/material_storage.h` and
`servers/rendering/dummy/storage/material_storage.h`. `servers/display/display_server.cpp` creates
the deko3d rendering context under `DEKO3D_ENABLED`, and `main/main.cpp` registers `deko3d` as a
driver and adds the `rendering/rendering_device/driver.switch` setting.

**Horizon's libc and headers** (all `SWITCH_ENABLED` guards). `drivers/unix/os_unix.cpp`,
`file_access_unix.cpp`, `file_access_unix_pipe.cpp`, `ip_unix.cpp`, `net_socket_unix.cpp` and
`syslog_logger.cpp`: no `syslog`, no FIFOs, an incomplete `<netinet/in.h>`, a different `inet_addr`
declaration and no usable signal handling. `thirdparty/manifold/src/svd.h` undefines `_S`, which
devkitPro headers define, and `thirdparty/mbedtls/godot/godot_mbedtls_platform.cpp` provides
`mbedtls_ms_time()`. `servers/rendering/storage/utilities.cpp` makes `Dependency::~Dependency`
unhook a leaked instance in every build rather than only debug ones; that fix is not Switch
specific, but only this port ever hit it.

**History.** `platform/switch/switch_build_stamp.h` is generated by every build and gitignored. An
early commit tracked it, which made every rebase stop on an untracked file; it is no longer in the
branch's history.
