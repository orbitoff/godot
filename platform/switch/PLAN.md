# Godot Engine on Nintendo Switch: design notes

This is the reference for the Switch platform on the `orbydot` branch: how it is built, the rules its
code obeys, and the things hardware taught us. It used to carry a phase-by-phase development log
(P0 to P8); that is in the branch's history if it is ever needed, and is not repeated here.

- `README.md` — how to build, export, run and test on hardware.
- `PLAN.md` §11 — the fork itself and the edits it makes to shared engine code.

## 1. Scope

An out-of-tree platform: homebrew for consoles running Atmosphère, and for Switch emulators that
run `deko3d` NRO files. It is not part of upstream Godot, no export templates are distributed, and
nothing here is sent upstream (a local deko3d is linked; see §8). Everything the engine needs that
deko3d lacks is emulated inside `drivers/deko3d`, so the port's footprint on shared engine code
stays at the handful of edits listed in §11.

## 2. Architecture

```
main/main.cpp ──► DisplayServerSwitch ──► RenderingContextDriverDeko3D ──► RenderingDeviceDriverDeko3D
                        │                        (DkDevice, DkQueue,                 (the RD virtuals)
                        │                         NWindow → DkSwapchain)
                        ├── OS_Switch : OS_Unix (files, threads, time, dirs, net via libnx devoptab)
                        ├── Input: libnx hid (+ touch)
                        └── AudioDriverSwitch (audren)
```

`platform/switch/` holds the platform layer (`os_switch`, `display_server_switch`, `joypad_switch`,
`audio_driver_switch`, `deko3d_presenter`, `logger_switch`, the ExporterPlugin, the shader baker
plugin, and `switch_glue.{c,h}`, the only file that includes libnx headers). `drivers/deko3d/` holds
the rendering context, the rendering device driver, the shader container and the deko3d common
helpers. `tools/` holds the tracked `sw` closed-loop tool, its `sw.py` and `dksh_bake.py`.

### Memory

deko3d memory is unified: one `DkMemBlock` is both CPU- and GPU-addressable, so `buffer_map()` is
`dkMemBlockGetCpuAddr()+offset` and `buffer_get_device_address()` is `dkMemBlockGetGpuAddr()+offset`.
Each memblock costs an nvmap handle and a GPU mapping, and Godot creates thousands of buffers, so:

- Large arenas (64 MiB steps) with an offset allocator; buffers, textures and images are
  `{block, offset, size}` slices of one.
- Code blocks are never freed (deko3d cannot reuse a code-segment mapping), only reused. Keep
  `DK_SHADER_CODE_UNUSABLE_SIZE` free at the end and align shaders to 0x100.
- Dynamic buffers map onto per-frame ring slices inside one arena rather than re-uploading.
- Frees are deferred and gated on the per-submission fences; the queue is drained before a memblock
  is destroyed.

### Render passes, state and the swapchain

deko3d has no render pass objects, no subpasses, no semaphores and no layout transitions, so the
driver emulates them: a render pass stores its attachments and load/store ops, subpasses become
barrier-separated passes, fences serve as semaphores, and transitions are no-ops
(`API_TRAIT_TEXTURES_REQUIRE_LAYOUT_TRANSITIONS = false`).

Pipeline state persists in the command stream between command lists: every pass must bind
everything it depends on, which is why viewport and scissor are set before indexed draws (a missing
reset drew each shadow-atlas region over the whole atlas). Clears go per attachment with a
full-frame scissor, MSAA resolves per subpass, and a texture's image type follows the texture
(2DMS, 2DMSArray, 2DArray, CubemapArray, 1DArray).

The swapchain has three images on `nwindowGetDefault()` and lives in `deko3d_presenter`. Its
framebuffers are created once per image and freed with the swapchain. `nwindowSetDimensions` is
refused while buffers are registered, so a resize destroys the old swapchain first; the acquire
then reports `resize_required` and `swap_chain_resize` sets the window dimensions. The render
resolution comes from `appletGetDefaultDisplayResolution` (docked, and the TV output setting),
polled every 30 frames; a change also calls the engine's rect-changed callback.

### A cheap render target gotcha

deko3d picks an image's tile height from 1.5x the height and shrinks it per level when sizing
storage, but image views only shrink it for `mipLevelOffset != 0`. Short images (6 to 8 rows) were
therefore written with 2-GOB tiles into 1-GOB storage. `texture_create` passes the already-shrunk
size with `DkImageFlags_CustomTileSize` so every path agrees. New textures are zeroed: an
uninitialized render target showed junk for a frame.

## 3. Shaders

There is no shader compiler on the console: every shader is compiled and translated on the PC at
export time, and the template only copies DKSH code into code memory and builds a `DkShader`.

```
RD GLSL (glslang) → SPIR-V → SPIRV-Cross (vulkan_semantics=false,
emit_push_constant_as_uniform_buffer=true) → GLSL 460 → binding flatten, spec constants, patches
→ uam → DKSH → shader cache in the PCK
```

What the baker (`tools/dksh_bake.py`) rewrites, and why:

- **Bindings**: deko3d has flat per-stage slots and no descriptor sets; the baker maps Godot's
  bindings to dense per-stage slots and records the map in the container, which `uniform_set_create`
  inverts. Samplers are combined textures, so a standalone sampler keeps no slot of its own.
- **Specialization constants**: they become a std140 block at slot 15, filled per pipeline with
  `dkCmdBufPushConstants`, with a set-mask so unset constants keep their declared defaults. Those
  branches stop constant-folding on Maxwell; the alternative was a pipeline per combination.
- **Clip-space Y**: deko3d's installed version maps +Y up with an upper-left origin and a
  negative-height viewport breaks its clip rect, so every vertex shader's `main` is wrapped to
  negate `gl_Position.y`.
- **Shadow compare**: hardware compare is disabled and the shader compares, with GREATER (reversed
  Z), not LESS_OR_EQUAL.
- **CRS stack**: `uam` sets the call/reconvergence stack size to 0 for graphics stages, so deep
  divergence in the light loop overflowed the on-chip stack with nowhere to spill, which is a wild
  program counter (fault info `0xd03`). The baker reserves 0x800 for every graphics stage and adds
  it to `per_warp_scratch_sz`; the queue reserves 64 KiB of scratch per warp.
- **Integer division**: `uam` lowers `/` and `%` by a *variable* divisor to float code that returns
  garbage, so those sites are rewritten to `dk_udiv`, `dk_umod` and `dk_idiv`. A rule that stops
  matching, or any shader that still triggers the warning, prints `Switch baker: ...`, which the
  editor shows as a warning: react to it, do not ignore it.
- **Read-only light arrays become uniform buffers** (`OmniLights`, `SpotLights`, `AreaLights`,
  `ReflectionProbeData`, `Decals`): storage-buffer reads are uncached global loads, uniform-buffer
  reads go through the constant cache. The promotion is only done when std140 and std430 layouts
  are identical, and the binding carries `PROMOTED_SLOT_FLAG` (0x10000) so the driver binds it as a
  uniform buffer.
- **Type macros are expanded before classification**: `uniform SAMPLER_FORMAT x;` used to be taken
  for a uniform buffer, handing out texture slots twice (the tonemap sampled the white default).
- **A variant missing from a baked group is disabled**, not fatal: there is no compiler to fill it
  in, and failing the group would take the rest of the shaders down with it.

The baker runs in the editor during export from the deko3d platform plugin, and sweeps every shader
the editor compiled (`MaterialStorage::shader_get_owned_list()`), because materials embedded in
scenes and shaders only reachable from scripts never pass through `_customize_resource()`.

`GODOT_SWITCH_GRAPHICS_CRS_SIZE`, `GODOT_SWITCH_COMPUTE_CRS_SIZE` and `GODOT_SWITCH_GLSL_PATCH=<json>`
(arbitrary text replacement in a shader's flattened GLSL) are debug hooks for bisecting a shader.

**The `mobile` feature tag must never be declared**: several `.mobile` overrides change generated
shader code, which the editor bakes without the tag, so the console would ask for shaders that were
never baked. Per-platform tuning goes through `.switch` overrides.

## 4. Rules the code obeys

- The engine never writes outside its own NRO folder.
- No `std::thread` in the driver's `initialize()`; the command stream is not thread safe.
- Never touch the GPU clock service (§7).
- `texture_get_nearest_supported_samples` caps MSAA at 8x, deko3d's highest mode.
- `platform/switch/debug_tools/` is local and gitignored; only `tools/sw`, `sw.py` and
  `dksh_bake.py` are tracked.
- Do not add files to `tools/` that only make sense for one game.
- Build hazard: `modules/modules_enabled.gen.h` and `modules/register_module_types.gen.cpp` are
  generated in the source tree and shared by every platform. Building the Windows editor leaves the
  editor's module set behind, and the Switch template then links modules that were never compiled
  for it (`undefined reference to initialize_betsy_module`). `sw build` clears them for every
  target switch; delete them plus `bin/obj/modules/register_module_types.gen.*.o` if you build by
  hand.

## 5. Input, audio, quitting

`joypad_switch` maps 8 pads, ZL/ZR as trigger axes, events only on change; touch is handled in
`DisplayServerSwitch::_process_touch` (the panel is 1280x720, scaled to the render size); audio is
`audren` at 48 kHz stereo with 3x1024 frames, mixed on its own thread; focus changes release held
buttons and silence audio. Plus is Start, Plus + Minus quits. libnx stays behind `switch_glue`.

## 6. A barrier before every draw

The level selector of a real project faulted the GPU in about two runs out of three: a texture-unit
page fault at the heap base plus garbage, in the main pass right after the sky draw. Bisected with
`--switch-gpu-serialize`, only a full barrier before every draw cures it (10 of 10 runs clean).
Waits at pass boundaries, after dispatches, at a change of shader, cache invalidations alone or
`DkBarrier_Primitives` do not.

**The mechanism is not pinned down.** The leading suspect is that the per-draw bindings (storage
buffer addresses, push constants, texture handles) live in a driver constant buffer that the command
stream rewrites before each draw while a long-running shader still reads it; deko3d puts a pipeline
nop before texture-handle updates and none before storage-buffer updates, and adding one did not
clearly cure it. If the cost ever matters (about 1.6 ms of GPU per frame on one project, 2.5 ms on
another), try a constant buffer per draw, or push constants as a real uniform buffer.

## 7. Performance, and the GPU clock

The system's own clocks are what the port uses: handheld leaves the GPU at 307.2 MHz, docked at
768 MHz. Measured on Last Pod Home, with `soft_shadow_filter_quality.switch=0` and a Switch-only
`scaling_3d_scale = 0.5`: handheld holds 30 fps (about 30 ms of GPU per frame), docked 1080p is
23 ms, docked 720p 11.2 ms. The desktop defaults cost about 56 ms per frame. A heavier project (a
level selector with a shadowed directional light, a shadowed omni light, glow, particles and a
second viewport) spent 64 ms of GPU per frame: main pass 16.4 ms, canvas pass 7.4 ms, a small 49x27
blur 5.4 ms, four tonemap passes about 9 ms. Passes costing far more than their pixel count suggests
a stall, not arithmetic.

Levers, in order of effect: `.mobile`-style quality settings through `.switch` overrides (shadow
quality and atlas size, glow, tonemap options), render scale, resolving the post/canvas chain at a
lower resolution, and shader-side cost (fp16, runtime specialization-constant branches, hardware
shadow compare).

**The clock service is off limits.** Writing the GPU clock through `clkrst` crashed the `pcv` system
module (2011-0102) and took `ptm`, `Bus` and Atmosphère down with it; a later run that only *read*
clocks crashed the same way. The clock code was removed. Do not touch it without a plan for a
console that may reboot.

## 8. Diagnostics

Tracing and diagnostics stay in the port permanently, behind opt-in flags, and clean-ups never
remove them: every upstream rebase breaks something, and a flag that names the failing pass, draw,
dispatch or copy beats rounds of trial and error. Flags go in `<app dir>/args.txt`.

- `--switch-gpu-breadcrumbs`: markers around every render pass, draw, dispatch, copy, clear and
  barrier. On a GPU fault or timeout the log lists the last submissions and marks what started and
  never finished, with its push constants and buffers. `--switch-gpu-breadcrumbs=lite` leaves out
  the barriers (which otherwise hide the fault being hunted).
- `--switch-gpu-timing`: per-pass GPU timestamps every 120 frames (`--switch-gpu-timing-passes=N`
  says how many passes to list, 0 for all in frame order, each labeled with the shaders it drew).
- `--switch-trace-draws`: one line per draw (pass, index, shader, target, geometry, push constants,
  the head of each bound storage buffer).
- `--switch-gpu-serialize[=draw|compute|after-compute|pass][:BLDIS]`: waits before every draw and
  dispatch (or only draws, dispatches, after dispatches, at pass starts); the letters pick the
  barrier (`B` full, `F` fragments, `P` primitives) and the invalidations (`L` L2, `D` descriptors,
  `I` image, `S` shader). `-shader=A,B`, `-size=MIN-MAX` (framebuffer width) and `-draw=A-B` narrow
  which draws wait. This is how §6 was found.
- `--switch-no-draw-barrier`: removes the barrier of §6, for A/B measurements only.
- `--switch-debug-skip-shader=A,B`, `--switch-debug-bind-only=A,B`, `--switch-debug-compute-texture-override`,
  `--switch-scratch-per-warp=N`: skip a shader, bind without launching, override compute textures,
  change the queue's scratch size.
- `--verbose`: engine verbose output.
- Always on, printed only when something goes wrong: the GPU fault report (the memblock nearest the
  faulting address and who created it), upload/readback bounds checks, deko3d's own error callback.
- The local deko3d (`switch_deko3d_dir`, default `$DEVKITPRO/deko3d`, branch `godot-switch` from
  v0.5.0) prints its work-buffer layout at queue creation and, after a fault, every compute job's
  QMD and bindings. Rebuild it with `make clean` (both libraries) and relink the template.

Fault info decoding: `0x100`, `0x400` and `0xa00` are texture units reading unmapped memory;
`0xd03` is a wild program counter caught by the GPC constant/instruction cache (§3, CRS stack).

## 9. Not implemented

As of 4.8.1-rc: the software keyboard (`swkbd`) and rumble; the `TonemapMobile` subpass variants
(disabled through the framebuffer-fetch trait, §11); integer-division rules for `SsilInterleave` and
`SdfgiDebugProbes` (unused by the mobile renderer); objects some projects leak at exit (harmless);
the boot-time `Object '' already has member ''` and `Table::configured` warnings; and a
command-buffer memblock path that allocates new blocks instead of reusing them. Docked 1080p at
60 fps and handheld at 60 fps on heavier projects are still open (§7).

## 10. Testing on hardware

`README.md` documents the closed-loop tool (`tools/sw`), which builds, exports, launches, drives
input, takes screenshots and collects logs and crash reports. A run's `outcome: completed` only
means the game stayed alive until the tool quit it: read the screenshots, and grep the log for
`GPU fault at`.

## 11. The fork: upstream policy and the engine-side edits

`orbydot` is the studio's fork of Godot: upstream plus the Switch platform plus anything the
studio's projects need that upstream does not provide. It is not a release branch and does not wait
for stable releases: it is rebased onto the newest upstream commit whenever the studio needs one
(`4.8` now, then `4.9-dev` as soon as upstream opens it, and so on). One branch always on the newest
upstream means a change is available to the PC editor and the console template at the same time.

The update commands are in the README. Two rules come from experience:

- The editor and the template must be built at the same commit: the exported shaders are keyed by
  that commit, and `sw export` refuses a mismatch.
- Re-export with `--clean` after every update and read any `Switch baker:` line in the log (§3).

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
a variant that the baked group does not contain instead of failing the whole group.
`editor/export/shader_baker/shader_baker_export_plugin.{cpp,h}` sweeps the shaders no exported
resource points at, which needs `shader_get_owned_list()` on
`renderer_rd/storage_rd/material_storage.{cpp,h}`, `servers/rendering/storage/material_storage.h`,
`drivers/gles3/storage/material_storage.h` and `servers/rendering/dummy/storage/material_storage.h`.
`servers/display/display_server.cpp` creates the deko3d rendering context under `DEKO3D_ENABLED`,
and `main/main.cpp` registers `deko3d` as a driver and adds the
`rendering/rendering_device/driver.switch` setting.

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
