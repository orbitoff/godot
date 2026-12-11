# Godot Engine — Nintendo Switch (Horizon OS, homebrew) platform

Status: **P0 to P7 complete**: the editor builds the pack, the template runs real projects on
hardware with input, touch and audio (see `PLAN.md` for the phases, §33 for the open performance work).

> This is an out-of-tree platform. It is not part of upstream Godot (see `PLAN.md` §2), and no
> export templates are distributed. It builds homebrew for consoles running Atmosphère and for
> Switch emulators that support `deko3d` NROs.

## Branch and upstream policy

This work lives on the `orbydot` branch, the studio's fork: upstream Godot `4.8` plus the Switch
platform plus whatever the studio's own projects need that upstream does not provide. The branch
rides along with upstream instead of sitting on a release: it is rebased onto the newest upstream
commit (today the `4.8` branch, later `4.9-dev`) rather than waiting for the next stable release,
so one change serves both the PC editor and the console template.

Updating, from a clean tree:

```bash
git fetch origin
git rebase origin/4.8                 # or origin/master once 4.9-dev opens
platform/switch/tools/sw build --target editor
platform/switch/tools/sw build        # editor and template must be built at the same commit
platform/switch/tools/sw export <project> --clean   # re-bake the shaders with the new editor
```

The two builds must share a commit because the exported shaders are keyed by it (`sw export`
refuses otherwise: the pack would not match the template). A rebase has never conflicted inside
`platform/switch/` or `drivers/deko3d/`, which upstream does not touch; conflicts can only come
from the small edits the port makes to shared engine files, all listed with their reason in
`PLAN.md` §34. After an update, run a project on hardware: the closed-loop tool's scenarios are
the quick check (`PLAN.md` §22).

## Requirements

- [devkitPro](https://devkitpro.org/wiki/Getting_Started) with the `switch-dev` group
  (`devkitA64`, `libnx` ≥ 4.x with `libdeko3d.a`, `tools/bin/{nacptool,elf2nro,uam,nxlink}`).
  This plan was developed against `devkitPro` at `C:\Development\devkitPro`.
- Python 3 + SCons (Godot's `.venv` works).

`DEVKITPRO` must point at the devkitPro **root** (the directory containing `devkitA64/` and
`libnx/`), and it must stay set while linking: `libnx/switch.specs` resolves the linker script with
`%:getenv(DEVKITPRO ...)`. The build sets it for child processes; if it is not in your environment,
`detect.py` falls back to `C:/devkitPro` and `C:/Development/devkitPro` on Windows.

## Build

```bash
export DEVKITPRO=/c/Development/devkitPro   # Windows shells: set DEVKITPRO=C:\Development\devkitPro

# Debug template (keeps symbols out of the NRO by default; add debug_symbols=yes when you need them)
scons platform=switch target=template_debug -j8

# Release template (what you ship)
scons platform=switch target=template_release -j8
```

Artifacts:

```
bin/godot.switch.template_debug.arm64.nro    # the file to copy to the SD card
bin/godot.switch.template_release.arm64.nro  # same, release build
bin/godot.switch.template_debug.arm64        # ELF (linker output for elf2nro, addr2line)
```

Only the `.nro` goes to the console; icon and NACP metadata are bundled inside it. The NACP itself is an
intermediate and is written to `bin/obj/platform/switch/`. The ELF stays in `bin/` because it is the only
file that can turn a crash address into a symbol (`debug_symbols=yes` when you need that).

**Every build produces a `.nro` of exactly the same size** (segment padding), so file size can never be
used to tell builds apart. The engine reports its own build time at boot instead (see *Logs* below).

Useful options:

| Option | Default | Meaning |
|---|---|---|
| `switch_title`, `switch_author`, `switch_version`, `switch_titleid` | Godot Engine / … / 1.0.0 / 0100000000001000 | NACP metadata written into the `.nro`. |
| `switch_icon` | devkitPro default icon | Path to the `.jpg` embedded in the `.nro`. |
| `switch_deko3d_debug` | `yes` | Link `libdeko3dd` (validation layer) instead of `libdeko3d`. |

The editor is not supported on the console: `target` defaults to `template_release`.

## Logs

Everything the engine prints is written to the SD card **and** to `stdout`, in a `logs/` folder **next to
the `.nro`** (so `sdmc:/switch/godot2/godot.nro` logs to `sdmc:/switch/godot2/logs/`):

```
<app dir>/logs/godot.log        # current run
<app dir>/logs/godot.prev.log   # the previous run (kept when a run ends badly)
```

Before anything else runs, `main()` writes a stamp with plain stdio - no engine, no logger - so a run
that dies during startup is still visible:

```
sdmc:/boot-stamp.txt
```

Its content is the **build time**, the argument count and `argv` of the running binary:

```
build: Nov 24 2026 13:34:47
argc: 1
argv[0]: sdmc:/switch/godot/godot.nro
```

If `boot-stamp.txt` does not exist after a launch, the `.nro` on the card is not the build you think it
is (or it failed to load). The first line of `godot.log` repeats it:
`Switch: === platform build Nov 24 2026 13:34:47 ===`.

The file logger is installed in the `OS_Switch` constructor, before `Main::setup()`, so even the
earliest failures (missing `.pck`, invalid rendering driver, -) are recorded. It flushes every line:
a hard exit loses nothing. When the NRO is launched from **hbmenu** this is the only output you get -
`stdout` is only redirected when the application is started through `nxlink`/netloader.

A first launch with no `.pck` and no graphics driver produces, in that file, the boot banner and then
one of:

- `ERROR: Unknown renderer name 'forward_plus', aborting.` - no rendering driver is built yet
  (deko3d arrives in P2); pass `--headless --rendering-driver dummy`.
- `ERROR: Couldn't load project data at path ...` - the `.pck` is missing (the export plugin is P3).

Both end the process within a second or two, which is exactly the "black, then it closes" behavior.
There is no DisplayServer yet either, so nothing would be drawn even with a valid project.

### Passing arguments without nxlink

hbmenu launches an NRO with no arguments at all. For local testing, put them in a file:

```
sdmc:/switch/godot/args.txt      # whitespace or newline separated, appended to the loader's args
```

e.g. `--headless --rendering-method dummy --rendering-driver dummy`. Debug templates are built with
`disable_path_overrides=no`, so `--path`/`--main-pack` work; release templates are not, like on the other
platforms.

The working directory is the launch folder, so a project placed **next to the `.nro`** (with its
`project.godot`) needs no `--path` at all. If the project lives in a subfolder, pass its absolute path:
`--path sdmc:/switch/<game>/project`.

### Executable path discovery

hbmenu does not always pass the `.nro` file name as `argv[0]` - it passes the **folder**
(`sdmc:/switch/godot`). Godot derives the resource pack location from the executable path, so the
platform resolves the real file by scanning that folder for a `.nro` (logged as
`Switch: executable '...'`). This is what makes `<nro folder>/<nro basename>.pck` discoverable.

## Smoke test (no project data needed)

Validates the platform on real hardware without the export pipeline. Two ways to trigger it:

```bash
# a) with nxlink: uploads to sdmc:/switch/godot/godot.nro and starts the stdio server, so the whole
#    log streams to the PC as well. `-p` is the file path relative to sdmc:/switch/, `-a` is the
#    console address (only needed if auto-detection fails) and `-s` starts the stdout/stderr server.
#    hbmenu needs its netloader open (Y); Sphaira listens in the background.
nxlink -s -p godot/godot.nro --args="--switch-smoke-test" bin/godot.switch.template_debug.arm64.nro

# b) from hbmenu: create this empty file on the SD card first, then just launch the NRO
#    sdmc:/switch/godot/smoke_test
```

It checks clocks, hardware entropy, directory creation, file write/read roundtrip, directory listing
and thread spawn/join, logs each result, and ends with `=== SMOKE TEST: PASS ===` (or `FAIL (n)`).
The exit code is 0 on success.

## Exporting a pack

The editor gets an export platform named **Nintendo Switch**. Build the editor on the host (the
exporter is editor-side code, so the console build does not need it), then:

```bash
# pack only - no template needed, this is the "just the .pck" path
godot.windows.editor.x86_64.exe --headless --path <project> --export-pack "Nintendo Switch" game.pck

# full export - produces game.nro (from the template) plus game.pck next to it
godot.windows.editor.x86_64.exe --headless --path <project> --export-release "Nintendo Switch" bin/game.nro
```

Preset options:

| Option | Meaning |
|---|---|
| `custom_template/debug`, `custom_template/release` | Engine ELF (`bin/godot.switch.template_debug.arm64`) or a prebuilt `.nro`. With an ELF the exporter runs `nacptool` + `elf2nro` so the game gets its own title and icon. |
| `nro/enabled` | Off = export only the `.pck`, at exactly the path given. |
| `nro/icon`, `nro/title`, `nro/author`, `nro/version`, `nro/title_id` | NACP metadata. |
| `tools/devkitpro` | devkitPro root, defaults to the `DEVKITPRO` environment variable. |

The pack is written as `<nro basename>.pck` because that is the name the engine looks for next to the
executable (`godot.nro` -> `godot.pck`).

## Run

There is now a real display server (`DisplayServerSwitch`) that owns a **deko3d swapchain** and presents
a solid colour every frame, plus the built-in headless one. The RenderingDevice backend (P4) is not
written yet, so the renderer is still `dummy`: nothing is drawn by the engine, but the swapchain, vsync,
dock/undock and resolution switching are exercised.

`args.txt` for a normal run:

```
--rendering-method dummy --rendering-driver dummy
```

Expected: a dark blue-grey screen at the display's refresh rate, `Switch: quit requested (Plus + Minus).`
exiting on Plus and Minus held together. The log reports the swapchain size (the system's resolution) through
`Switch: %s on %s, ...` diagnostics and the app-dir listing.

The headless path is still available:

```bash
# Copy bin/godot.switch.template_debug.arm64.nro to the SD card, e.g. sdmc:/switch/godot/godot.nro
# Launch it through nxlink (the log is then streamed back over the network).
# `-s` runs the stdio server, `-p` is the destination file relative to `sdmc:/switch/`,
# `-a <ip>` is only needed when the console cannot be found automatically.
nxlink -s -p godot/godot.nro --args="--headless --rendering-driver dummy" bin/godot.switch.template_debug.arm64.nro
```

Launch the application through title override (full-memory mode): applet mode only receives a small
fraction of the console's memory, and the engine logs a warning about it.

`stdout`/`stderr` are redirected to the `nxlink` host automatically whenever libnx knows the host
address (i.e. when the NRO was started by `nxlink` or by hbmenu's netloader).

### Getting files off the console

`nxlink` only *pushes* (NRO upload) and serves stdio: **it has no download mode**. To read the log:

- **No transfer needed**: run with `nxlink -s ... | tee switch_smoke.log`. The file logger mirrors
  everything to `stdout`, so the streamed output is identical to `godot.log`.
- **FTP**: run `ftpd` / `ftpsrv` / `sys-ftpd` on the console (port 5000, anonymous by default), then
  `curl -s ftp://<console-ip>:5000/switch/godot/logs/godot.log`. Any FTP client works.
- **microSD**: power off, put the card in a reader, copy `sdmc:/switch/godot/logs/`.

## Testing on hardware

`platform/switch/tools/sw` runs games on a console without anyone holding it: it sends and starts the
`.nro`, presses buttons, touches the screen, takes screenshots, collects logs and crash reports, and
brings the console back after a crash. Everything a run produces lands in `bin/sw/runs/<time>-<project>/`
with a `summary.txt` on top (outcome, markers, error lines, symbolized crash reports).

### On the console (once)

1. Atmosphere.
2. [sys-botbase](https://github.com/olliz0r/sys-botbase) 2.5 or later: copy its
   `atmosphere/contents/430000000000000B/` (with `flags/boot2.flag`) to the SD card and reboot. It
   listens on TCP 6000 for input, screenshots and the running title.
3. [Sphaira](https://github.com/ITotalJustice/sphaira) installed as a HOME menu shortcut (Sphaira can
   install a forwarder for itself). Leave its nxlink on (the default) and enable its FTP server
   (Y > Network > FTP). Launched from the shortcut it runs with full memory, and as the most recently
   played title it stays on the first tile, which is what recovery relaunches.
4. System Settings: auto-sleep off, and the console on a charger that keeps up.

The tool sends sys-botbase commands, so keep the console off Nintendo's network.

### On the PC (once)

- devkitPro with `nxlink` and the AArch64 toolchain (`DEVKITPRO` set, or `"devkitpro"` in `sw.json`).
- Allow inbound connections for `nxlink` (it serves the game's output), e.g. on Windows:
  `New-NetFirewallRule -DisplayName nxlink -Direction Inbound -Program "<devkitPro>\tools\bin\nxlink.exe" -Action Allow`
- With Sphaira open on the console: `platform/switch/tools/sw init <console ip>`. This checks sys-botbase
  and FTP, records Sphaira's title ID and writes `platform/switch/debug_tools/sw.json` (local, untracked).

### Use

```bash
sw=platform/switch/tools/sw
$sw state                                   # home / menu (Sphaira) / app (a game, or Sphaira without FTP)
$sw launch --nro bin/game/game.nro --remote /switch/game --timeout 60 -- --switch-gpu-breadcrumbs
$sw last                                    # the last run's summary
$sw shot; $sw click A; $sw hold ZR 800; $sw stick L 0 1; $sw touch 640 360; $sw drag 100 600 600 600
$sw ls /switch/game; $sw pull --remote /switch/game --nro bin/game/game.nro; $sw kill; $sw recover
```

Projects used often go in `sw.json` as profiles (project folder, export preset, `.nro` path, SD folder),
which adds `$sw export <name> [--clean]` and `$sw launch <name>`. Scripted runs (`$sw run <file>`) are
text files of steps such as `launch`, `wait_text REGEX TIMEOUT`, `click A`, `touch X Y`, `shot NAME`;
`sw.py --help` lists them all. The tool's docstring explains how it reads the console's state and what
recovery does.

## Platform notes (things that bit us, keep in mind when porting more code)

- **libnx must never be included from a translation unit that also includes engine headers.**
  `<switch.h>` declares `Mutex`, `Thread`, `Event`, `Handle`, which collide with engine types. All
  libnx access goes through `switch_glue.h` / `switch_glue.c`.
- **PIC libraries.** devkitA64 ships a second set of libc/libstdc++/libgcc archives built with
  `-fPIC` in `aarch64-none-elf/lib/pic` and `lib/gcc/aarch64-none-elf/<ver>/pic`. They must be
  searched before the default archives: the default ones contain non-PIC objects whose
  `__cxxabiv1` RTTI tables end up in `.rodata`, which `switch.specs` (`-z text`) rejects as text
  relocations. `detect.py` adds those paths.
- **newlib gaps** (as of devkitA64 GCC 16.1.0): no `<sys/mman.h>`, `<sys/utime.h>`,
  `<dlfcn.h>`, `<syslog.h>`, `<execinfo.h>`, `<termios.h>`, `<sys/un.h>`, `<ifaddrs.h>`;
  declared but missing symbols: `pipe`, `fork`, `execvp`, `waitpid`, `mkfifo`, `sysconf`,
  `sigaction`, `posix_memalign`, `pthread_setname_np`, `if_indextoname`, `getrlimit`.
  `platform/switch/sys/un.h` is a shim; `posix_memalign` is implemented in `switch_glue.c`.
- **`_POSIX_VERSION` is not defined**, so mbedTLS cannot pick its own `mbedtls_ms_time()`; the build
  defines `MBEDTLS_PLATFORM_MS_TIME_ALT` and Godot's mbedTLS platform shim implements it.
- **Jolt** has no Horizon OS path; the build defines `JPH_PLATFORM_BSD` (POSIX semaphores +
  `__builtin_trap`), which is the closest available profile (the Linux path needs `prctl`).
- **newlib `<ctype.h>` defines `_S`** as a character-class bit, which collides with a local variable
  in `thirdparty/manifold/src/svd.h` (hence the `#undef _S` there).
- Disabled for this platform, because their dependencies do not build on bare-metal newlib:
  Embree (`modules/raycast`, occlusion culling), miniupnpc (`modules/upnp`), PCRE2 JIT
  (`builtin_pcre2_with_jit`).
- No `portlibs/switch` packages are required: everything comes from Godot's bundled `thirdparty/`.

## Input, audio and quitting

Controllers (handheld, Joy-Con pairs or single, Pro Controller; up to 8 players) arrive as Godot joypads.
Buttons map by position as Godot's `JoyButton` names expect: Nintendo B is `JOY_BUTTON_A` (bottom), A is
`JOY_BUTTON_B`, Y is `JOY_BUTTON_X`, X is `JOY_BUTTON_Y`; Plus/Minus are Start/Back, ZL/ZR are the trigger axes
(digital, 0 or 1). The handheld touch screen sends `InputEventScreenTouch`/`InputEventScreenDrag` in render
pixels. Audio is 48 kHz stereo through `audren` (about 64 ms queued). Leaving focus (HOME menu, sleep) sends
`NOTIFICATION_APPLICATION_FOCUS_OUT`, silences audio and releases held buttons.

**Plus + Minus** held together quit the engine without going through the HOME menu.

Diagnostics (add to `args.txt`): `--switch-gpu-timing` (per-pass GPU timestamps every 120 frames) and
`--switch-gpu-breadcrumbs` (on a GPU fault, the render pass and draw that started and never finished).

### Returning to the launcher on exit

Homebrew menus that **chainload** an NRO (Sphaira does) replace themselves with it, so when Godot
exits there is no parent to return to and Horizon shows the HOME menu. If the launcher supports
`envSetNextLoad`, Godot can start it again on exit: put the launcher's path in a file next to the NRO:

```
sdmc:/switch/last-pod-home/relaunch_on_exit.txt      ->  sdmc:/switch/sphaira/sphaira.nro
```

The file may point at an NRO or at its folder (the NRO inside is picked automatically, as the launcher
does). On quit the log says `Switch: relaunching '<path>' (<n> bytes) on exit.`; if it says
`Switch: relaunch target '<path>' not found` the path is wrong. A resolved path that still lands on the
HOME menu means the loader refused the chainload. Without
that file the behavior is untouched (exit to HOME). This is the only way to get "quit to the menu"
from inside the app - the alternative is launching Godot from a menu that stays resident (hbmenu does).

## Not implemented yet

DisplayServer/window, input (libnx `hid`), audio (`audren`), export plugin, and the `deko3d`
RenderingDevice driver. Tracked as P2…P8 in `PLAN.md`.
