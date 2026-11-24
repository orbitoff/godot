import os
import subprocess


def _devkitpro(env):
    return env["switch_devkitpro"]


def _tool(env, name):
    return os.path.join(_devkitpro(env), "tools", "bin", name)


def _run(env, args):
    print(" ".join(args))
    subprocess.check_call(args)


def make_nro(target, source, env):
    """Wrap the linked ELF into a homebrew `.nro` with NACP metadata and an icon."""
    devkitpro = _devkitpro(env)
    elf = str(source[0])
    nro = str(target[0])
    nacp = os.path.join("bin", "obj", "platform", "switch", os.path.basename(elf) + ".nacp")
    os.makedirs(os.path.dirname(nacp), exist_ok=True)

    icon = env.get("switch_icon", "")
    if icon:
        icon = os.path.abspath(icon)
        if not os.path.exists(icon):
            raise RuntimeError(f"Switch icon not found: {icon}")
    else:
        icon = os.path.join(devkitpro, "libnx", "default_icon.jpg")

    _run(
        env,
        [
            _tool(env, "nacptool"),
            "--create",
            env.get("switch_title", "Godot Engine"),
            env.get("switch_author", "Godot Engine contributors"),
            env.get("switch_version", "1.0.0"),
            nacp,
        ],
    )
    _run(
        env,
        [
            _tool(env, "elf2nro"),
            elf,
            nro,
            f"--icon={icon}",
            f"--nacp={nacp}",
        ],
    )

    print(f"Switch: built {nro}")


def make_build_stamp(target, source, env):
    """Writes the header holding the build timestamp printed at startup."""
    import datetime

    stamp = datetime.datetime.now().strftime("%b %e %Y %H:%M:%S")
    lines = [
        "// Generated on every build; do not edit.",
        "#pragma once",
        '#define SWITCH_PLATFORM_BUILD "' + stamp + '"',
        "",
    ]
    with open(str(target[0]), "w") as f:
        f.write(chr(10).join(lines))
    return 0
