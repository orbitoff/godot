import os
import sys
from typing import TYPE_CHECKING

from methods import print_error, print_warning
from platform_methods import validate_arch

if TYPE_CHECKING:
    from SCons.Script.SConscript import SConsEnvironment


def get_name():
    return "Switch"


def get_devkitpro_root():
    """Locate the devkitPro installation (the directory holding `devkitA64/` and `libnx/`)."""
    root = os.environ.get("DEVKITPRO", "")
    if root and os.path.isdir(os.path.join(root, "libnx")):
        return root

    # devkitPro's default install location on Windows (used by the graphical installer).
    if sys.platform.startswith("win"):
        for candidate in (
            os.path.join(os.environ.get("SystemDrive", "C:") + os.sep, "devkitPro"),
            "C:/devkitPro",
            "C:/Development/devkitPro",
        ):
            if os.path.isdir(os.path.join(candidate, "libnx")):
                return candidate

    for candidate in ("/opt/devkitpro",):
        if os.path.isdir(os.path.join(candidate, "libnx")):
            return candidate

    return ""


def can_build():
    root = get_devkitpro_root()
    return bool(root) and os.path.exists(os.path.join(root, "libnx", "include", "switch.h"))


def get_tools(env: "SConsEnvironment"):
    # Force GCC-style tooling, even when SCons runs on a Windows host with MSVC available.
    return ["gcc", "g++", "as", "ar", "link"]


def get_opts():
    from SCons.Variables import BoolVariable

    return [
        BoolVariable(
            "switch_gc_sections",
            "Drop unused sections when linking (set to 'no' to bisect link/section ordering issues)",
            True,
        ),
        BoolVariable(
            "switch_deko3d_debug",
            "Link the deko3d debug/validation library (libdeko3dd) instead of the release one",
            True,
        ),
        (
            "switch_deko3d_dir",
            "deko3d to link: 'auto' (a built checkout in $DEVKITPRO/deko3d, else libnx's), 'system' (libnx's) or a checkout path",
            "auto",
        ),
        ("switch_title", "NACP title", "Godot Engine"),
        ("switch_author", "NACP author", "Godot Engine contributors"),
        ("switch_version", "NACP version", "1.0.0"),
        ("switch_titleid", "NACP title ID", "0100000000001000"),
        ("switch_icon", "Icon (.jpg) embedded in the NRO (empty = devkitPro's default icon)", ""),
    ]


def get_flags():
    return {
        "arch": "arm64",
        # The editor cannot run on the console: templates only.
        "target": "template_release",
        "use_static_cpp": True,
        # Horizon OS has no Vulkan/OpenGL: deko3d is the only RenderingDevice driver.
        "vulkan": False,
        "opengl3": False,
        "deko3d": True,
        "supported": ["deko3d"],
        # PCRE2's SLJIT allocates executable memory through <sys/mman.h>, which newlib lacks.
        "builtin_pcre2_with_jit": False,
    }


def configure(env: "SConsEnvironment"):
    validate_arch(env["arch"], get_name(), ["arm64"])

    root = get_devkitpro_root()
    if not root:
        print_error(
            "devkitPro installation not found. Set the DEVKITPRO environment variable to the devkitPro root "
            "(the directory containing `devkitA64/` and `libnx/`)."
        )
        sys.exit(255)

    root = root.replace("\\", "/")
    env["switch_devkitpro"] = root
    # `libnx/switch.specs` resolves the linker script with %:getenv(DEVKITPRO ...), so the variable
    # must be visible to the linker subprocess as well.
    env["ENV"]["DEVKITPRO"] = root

    bin_dir = os.path.join(root, "devkitA64", "bin")
    if not os.path.isdir(bin_dir):
        print_error(f"devkitA64 not found in '{root}'. Install the 'switch-dev' group with dkp-pacman.")
        sys.exit(255)
    env.PrependENVPath("PATH", bin_dir)

    tool_prefix = os.path.join(bin_dir, "aarch64-none-elf-").replace("\\", "/")
    env["CC"] = tool_prefix + "gcc"
    env["CXX"] = tool_prefix + "g++"
    env["AR"] = tool_prefix + "ar"
    env["RANLIB"] = tool_prefix + "ranlib"
    env["AS"] = tool_prefix + "as"
    # `$LINK` defaults to `$CXX` with the g++ tool, which is what we want (C++ runtime).

    if env["PLATFORM"] == "win32":
        env.use_windows_spawn_fix()

    # Forward slashes: `-specs=` paths with backslashes break under POSIX-like shells.
    libnx_dir = os.path.join(root, "libnx").replace("\\", "/")
    portlibs_dir = os.path.join(root, "portlibs", "switch").replace("\\", "/")

    env.Prepend(CPPPATH=["#platform/switch", libnx_dir + "/include"])
    if os.path.isdir(portlibs_dir + "/include"):
        env.Prepend(CPPPATH=[portlibs_dir + "/include"])
    else:
        print_warning(
            "No devkitPro `portlibs/switch` found: only Godot's builtin thirdparty libraries will be available."
        )

    env.Append(CPPDEFINES=["SWITCH_ENABLED", "UNIX_ENABLED", "__SWITCH__"])
    if env["deko3d"]:
        env.AppendUnique(CPPDEFINES=["DEKO3D_ENABLED"])

    # Jolt has no Horizon OS path; its BSD profile uses __builtin_trap() and POSIX semaphores
    # (the Linux one needs prctl).
    env.Append(CPPDEFINES=["JPH_PLATFORM_BSD"])

    # newlib has no `_POSIX_VERSION`; the hook lives in godot_mbedtls_platform.cpp.
    env.Append(CPPDEFINES=["MBEDTLS_PLATFORM_MS_TIME_ALT", "MBEDTLS_PLATFORM_IS_UNIXLIKE"])

    # Horizon OS / Tegra X1 (Cortex-A57). -mtp=soft is required for PIE + newlib's thread pointer.
    env.Append(
        CCFLAGS=[
            "-march=armv8-a+crc+crypto",
            "-mtune=cortex-a57",
            "-mtp=soft",
            "-fPIE",
            "-ffunction-sections",
            "-fdata-sections",
        ]
    )

    env.Append(
        LINKFLAGS=[
            "-specs=" + libnx_dir + "/switch.specs",
        ]
    )
    if not env["switch_gc_sections"]:
        env.Append(LINKFLAGS=["-Wl,--no-gc-sections"])
    env.Append(LIBPATH=[libnx_dir + "/lib"])
    if os.path.isdir(portlibs_dir + "/lib"):
        env.Append(LIBPATH=[portlibs_dir + "/lib"])
    # deko3d before libnx: static link order, its debug build resolves symbols from libnx.
    env.Append(LIBS=["deko3dd" if env["switch_deko3d_debug"] else "deko3d", "nx"])
    # The port links its own deko3d build (a checkout with the port's fixes, see platform/switch/README.md) when one
    # is present: its headers and libraries go ahead of libnx's copy.
    deko3d_dir = env["switch_deko3d_dir"]
    if deko3d_dir == "auto":
        candidate = os.path.join(root, "deko3d").replace("\\", "/")
        deko3d_dir = candidate if os.path.isfile(candidate + "/lib/libdeko3d.a") else "system"
    if deko3d_dir != "system":
        if not os.path.isfile(deko3d_dir + "/lib/libdeko3d.a"):
            print_error("switch_deko3d_dir=%s has no lib/libdeko3d.a (build it with `make` there)." % deko3d_dir)
            sys.exit(255)
        env.Prepend(CPPPATH=[deko3d_dir + "/include"])
        env.Prepend(LIBPATH=[deko3d_dir + "/lib"])
        print("Switch: linking deko3d from %s." % deko3d_dir)
    else:
        print("Switch: linking libnx's deko3d.")

    # The default archives hold non-PIC objects whose RTTI tables land in `.rodata`, which `-z text`
    # rejects; `lib/pic` must be searched first.
    sysroot = os.path.join(root, "devkitA64", "aarch64-none-elf").replace("\\", "/")
    pic_paths = [sysroot + "/lib/pic"]
    gcc_root = os.path.join(root, "devkitA64", "lib", "gcc", "aarch64-none-elf").replace("\\", "/")
    if os.path.isdir(gcc_root):
        for gcc_version in sorted(os.listdir(gcc_root)):
            candidate = gcc_root + "/" + gcc_version + "/pic"
            if os.path.isdir(candidate):
                pic_paths.append(candidate)
    pic_paths = [path for path in pic_paths if os.path.isdir(path)]
    if not pic_paths:
        print_error("devkitA64 PIC libraries (`lib/pic`) not found; the executable cannot be linked as PIE.")
        sys.exit(255)
    env.Prepend(LIBPATH=pic_paths)

    env["PROGSUFFIX"] = ""
    env["SHLIBSUFFIX"] = ".a"
    env["LIBSUFFIX"] = ".a"

    # Debug templates allow `--path`/`--main-pack` so a project can be launched from the SD card
    # before the export plugin exists. Release templates keep them disabled, like other platforms.
    from SCons.Script import ARGUMENTS

    if env["target"] == "template_debug" and "disable_path_overrides" not in ARGUMENTS:
        env["disable_path_overrides"] = False
