#!/usr/bin/env python3
"""Closed-loop development tool for the Switch port: run and debug games on a console without holding it.

Drives the console from the PC:
  - sys-botbase (TCP 6000) for buttons, sticks, touch, screenshots and the running title;
  - Sphaira's built-in nxlink to send an .nro, start it, and stream its output live to the PC;
  - Sphaira's FTP server for .pck uploads, the game's log folder and Atmosphere crash reports.

Console setup (see platform/switch/README.md, "Testing on hardware"): Atmosphere, sys-botbase, Sphaira installed
as a HOME menu shortcut with nxlink on, auto-sleep off. Then, with Sphaira open on the console: `sw init <ip>`.

A run (`launch` or `run <scenario>`) records everything in bin/sw/runs/<time>-<project>/: the live log, the steps,
screenshots, the device logs and new crash reports (symbolized against the ELF in bin/), plus summary.txt. After a
crash the console is brought back to Sphaira on its own (error dialog -> HOME menu -> Sphaira on the first tile).

Device states, as this tool sees them:
  home  no application is running (HOME menu or the "software was closed" dialog);
  menu  the Sphaira shortcut is running and its FTP server answers;
  app   an application is running but FTP does not answer: our game (hbloader runs it inside Sphaira's
        application), or Sphaira with FTP turned off.

Local, untracked files live in platform/switch/debug_tools/: sw.json (console address, Sphaira's title ID,
project profiles) and scenarios/*.sw. A profile names a project to export and where it goes on the SD card:
  "projects": {"mygame": {"project_dir": "C:/games/mygame", "preset": "Nintendo Switch",
                          "nro": "bin/mygame/mygame.nro", "remote_dir": "/switch/mygame"}}
Without a profile, `launch` and `run` take --nro and --remote directly.

Scenarios are text files, one step per line (# starts a comment):
  launch [engine args]           wait SECONDS                 wait_text REGEX [TIMEOUT]
  wait_exit [TIMEOUT]            shot [NAME]                  quit (Plus + Minus)
  click BUTTON...                press BUTTON / release BUTTON    hold BUTTON... MS
  stick L|R X Y (-1..1)          touch X Y / touch_hold X Y MS    drag X1 Y1 X2 Y2 ...
  expect_crash
A game still running after the last step is screenshotted and quit.

Examples:
  sw init 192.168.1.20
  sw state                 sw shot                 sw click A              sw hold ZR 800
  sw stick L 0 1           sw touch 640 360        sw drag 100 600 600 600
  sw export mygame --clean
  sw launch mygame --timeout 90 -- --switch-gpu-breadcrumbs
  sw launch --nro bin/game/game.nro --remote /switch/game
  sw run level1.sw --project mygame
  sw last
"""

import argparse
import datetime
import ftplib
import hashlib
import json
import os
import re
import shlex
import shutil
import socket
import subprocess
import sys
import time
from pathlib import Path
from typing import Any

TOOLS_DIR = Path(__file__).resolve().parent
REPO = TOOLS_DIR.parents[2]
OUT_DIR = REPO / "bin" / "sw"
LOCAL_DIR = REPO / "platform" / "switch" / "debug_tools"
CONFIG_PATH = LOCAL_DIR / "sw.json"

DEFAULT_CONFIG: dict[str, Any] = {
    "host": None,
    "ftp_port": 5000,
    "botbase_port": 6000,
    "devkitpro": None,  # Defaults to $DEVKITPRO.
    # The title the recovery path relaunches from the HOME menu's first tile: the installed Sphaira shortcut.
    "menu_title_id": None,
    "default_project": None,
    "projects": {},
}

# Lines worth surfacing from a run's log.
MARKER_RE = re.compile(r"(SWITCH_BISECT:.*|SW_MARK:.*)")
PROBLEM_RE = re.compile(
    r"GPU page fault|Address: 0x|entered error state|GPU timeout|first unfinished|\[ALERT\]|Main::setup failed|"
    r"CRASH|Segmentation|abort|Fatal|bound uniforms|nearest live"
)

if hasattr(sys.stdout, "reconfigure"):
    sys.stdout.reconfigure(errors="replace")


def now_stamp():
    return datetime.datetime.now().strftime("%Y%m%d-%H%M%S")


def log(msg):
    print("[sw {}] {}".format(datetime.datetime.now().strftime("%H:%M:%S"), msg), flush=True)


# --- configuration -------------------------------------------------------------------------------------------


def load_config():
    cfg = dict(DEFAULT_CONFIG)
    if CONFIG_PATH.exists():
        with open(CONFIG_PATH, encoding="utf-8") as f:
            cfg.update(json.load(f))
    cfg["devkitpro"] = cfg["devkitpro"] or os.environ.get("DEVKITPRO") or "/opt/devkitpro"
    return cfg


def save_config(cfg):
    LOCAL_DIR.mkdir(parents=True, exist_ok=True)
    with open(CONFIG_PATH, "w", encoding="utf-8", newline="\n") as f:
        json.dump(cfg, f, indent=4)


def require_console(cfg):
    if not cfg["host"] or not cfg["menu_title_id"]:
        sys.exit("not set up yet: open Sphaira on the console, then run `sw init <console ip>`")


def repo_path(p):
    p = Path(p)
    return p if p.is_absolute() else REPO / p


def get_project(cfg, name, args=None):
    """A profile from sw.json, or one made from --nro and --remote."""
    nro = getattr(args, "nro", None)
    if nro:
        remote = getattr(args, "remote", None) or "/switch/" + Path(nro).stem
        return {"name": Path(nro).stem, "nro": nro, "remote_dir": remote}
    name = name or cfg["default_project"]
    if name not in cfg["projects"]:
        known = ", ".join(cfg["projects"]) or f"none; add them to {CONFIG_PATH}"
        sys.exit(f"unknown project '{name}' (known: {known}), or pass --nro")
    p = dict(cfg["projects"][name])
    p["name"] = name
    return p


def devkit_tool(cfg, relative):
    """A devkitPro executable, with Windows' .exe suffix where it exists."""
    path = Path(cfg["devkitpro"]) / relative
    return path.with_name(path.name + ".exe") if path.with_name(path.name + ".exe").exists() else path


def build_stamp(path):
    try:
        data = Path(path).read_bytes()
    except OSError:
        return None
    found = re.findall(rb"[A-Z][a-z]{2} [ 0-9]\d \d{4} \d\d:\d\d:\d\d", data)
    return found[-1].decode() if found else None


# --- sys-botbase ---------------------------------------------------------------------------------------------

BUTTONS = {
    "A",
    "B",
    "X",
    "Y",
    "L",
    "R",
    "ZL",
    "ZR",
    "PLUS",
    "MINUS",
    "DUP",
    "DDOWN",
    "DLEFT",
    "DRIGHT",
    "DU",
    "DD",
    "DL",
    "DR",
    "LSTICK",
    "RSTICK",
    "HOME",
    "CAPTURE",
}


class Bot:
    def __init__(self, cfg):
        self.cfg = cfg
        self.sock = None

    def _connect(self):
        if self.sock is None:
            self.sock = socket.create_connection((self.cfg["host"], self.cfg["botbase_port"]), timeout=5)

    def send(self, command):
        for attempt in range(2):
            try:
                self._connect()
                self.sock.sendall((command + "\r\n").encode())
                return
            except OSError:
                self.close()
                if attempt:
                    raise
                time.sleep(1)

    def ask(self, command, timeout=15):
        self.send(command)
        self.sock.settimeout(timeout)
        buf = b""
        while not buf.endswith(b"\n"):
            chunk = self.sock.recv(1 << 20)
            if not chunk:
                break
            buf += chunk
        return buf.strip().decode(errors="replace")

    def close(self):
        if self.sock is not None:
            try:
                self.sock.close()
            except OSError:
                pass
            self.sock = None

    def title(self):
        reply = self.ask("getTitleID")
        try:
            return reply.upper() if int(reply, 16) != 0 else ""
        except ValueError:
            return ""

    def shot(self, path):
        data = bytes.fromhex(self.ask("pixelPeek", timeout=20))
        Path(path).parent.mkdir(parents=True, exist_ok=True)
        Path(path).write_bytes(data)
        return path

    @staticmethod
    def _button(name):
        name = name.upper()
        if name not in BUTTONS:
            sys.exit("unknown button '{}' (known: {})".format(name, " ".join(sorted(BUTTONS))))
        return name

    def click(self, button):
        self.send("click " + self._button(button))
        time.sleep(0.1)

    def press(self, button):
        self.send("press " + self._button(button))

    def release(self, button):
        self.send("release " + self._button(button))

    def hold(self, buttons, ms):
        for b in buttons:
            self.press(b)
        time.sleep(ms / 1000.0)
        for b in buttons:
            self.release(b)

    def stick(self, side, x, y):
        # x, y in [-1, 1]; up is positive y.
        def to_raw(v):
            return max(-0x8000, min(0x7FFF, int(round(float(v) * 0x7FFF))))

        stick = "LEFT" if side.upper().startswith("L") else "RIGHT"
        self.send(f"setStick {stick} {to_raw(x)} {to_raw(y)}")

    def touch(self, x, y):
        self.send(f"touch {int(x)} {int(y)}")

    def touch_hold(self, x, y, ms):
        self.send(f"touchHold {int(x)} {int(y)} {int(ms)}")

    def drag(self, points):
        self.send("touchDraw " + " ".join(str(int(v)) for v in points))

    def detach(self):
        self.send("detachController")


# --- FTP -----------------------------------------------------------------------------------------------------


def ftp_connect(cfg, timeout=10):
    f = ftplib.FTP()
    f.connect(cfg["host"], cfg["ftp_port"], timeout=timeout)
    f.login()
    f.set_pasv(True)
    f.voidcmd("TYPE I")
    return f


def ftp_up(cfg):
    try:
        ftp_connect(cfg, timeout=4).quit()
        return True
    except (OSError, ftplib.Error):
        return False


def rpath(path):
    """Device paths are absolute from the SD card root; a missing leading slash is fine."""
    return "/" + str(path).replace("\\", "/").lstrip("/")


def ftp_list(f, path):
    """[(name, is_dir, size, mtime text)] for a directory; [] if it does not exist."""
    lines = []
    try:
        f.retrlines("LIST " + rpath(path), lines.append)
    except (ftplib.error_perm, ftplib.error_temp):
        return []
    out = []
    for line in lines:
        parts = line.split(None, 8)
        if len(parts) < 9:
            continue
        out.append((parts[8], line.startswith("d"), int(parts[4]), " ".join(parts[5:8])))
    return out


def ftp_size(f, path):
    try:
        return f.size(rpath(path))
    except ftplib.Error:
        return None


def ftp_makedirs(f, path):
    parts = [p for p in rpath(path).split("/") if p]
    for i in range(len(parts)):
        try:
            f.mkd("/" + "/".join(parts[: i + 1]))
        except ftplib.error_perm:
            pass  # Already exists.


def ftp_push(f, local, remote):
    local = Path(local)
    remote = rpath(remote)
    ftp_makedirs(f, remote.rsplit("/", 1)[0])
    size = local.stat().st_size
    t = time.time()
    with open(local, "rb") as src:
        f.storbinary("STOR " + remote, src, blocksize=1 << 20)
    remote_size = ftp_size(f, remote)
    if remote_size != size:
        raise RuntimeError(f"upload of {remote}: remote size {remote_size}, local {size}")
    log(f"pushed {remote} ({size} bytes, {size / 1e6 / max(time.time() - t, 0.01):.1f} MB/s)")


def ftp_pull(f, remote, local):
    Path(local).parent.mkdir(parents=True, exist_ok=True)
    with open(local, "wb") as dst:
        f.retrbinary("RETR " + remote, dst.write, blocksize=1 << 20)


def ftp_rmtree(f, path):
    for name, is_dir, _, _ in ftp_list(f, path):
        child = path.rstrip("/") + "/" + name
        if is_dir:
            ftp_rmtree(f, child)
        else:
            f.delete(child)
    f.rmd(path)


def pushed_cache():
    path = OUT_DIR / "pushed.json"
    return json.loads(path.read_text()) if path.exists() else {}


def deploy_pck(cfg, project, force=False):
    """Uploads the project's .pck when it differs from the last one pushed (sizes repeat between builds)."""
    pck = repo_path(project["nro"]).with_suffix(".pck")
    if not pck.exists():
        log(f"no {pck.name}; nothing to deploy")
        return
    digest = hashlib.sha256(pck.read_bytes()).hexdigest()
    remote = project["remote_dir"].rstrip("/") + "/" + pck.name
    cache = pushed_cache()
    f = ftp_connect(cfg)
    if not force and cache.get(remote) == digest and ftp_size(f, remote) == pck.stat().st_size:
        log(f"{pck.name} unchanged on the device")
    else:
        ftp_push(f, pck, remote)
        cache[remote] = digest
        OUT_DIR.mkdir(parents=True, exist_ok=True)
        (OUT_DIR / "pushed.json").write_text(json.dumps(cache, indent=1))
    f.quit()


# --- crash reports -----------------------------------------------------------------------------------------


def symbolize_crash_report(cfg, report_path, expected_stamp):
    """Summary lines for an Atmosphere crash report: exception, then the crashed thread's frames as source lines."""
    text = Path(report_path).read_text(encoding="utf-8", errors="replace")
    out = []
    exc_type = re.search(r"Exception Info:\s*\n\s*Type:\s*(.+)", text)
    exc_addr = re.search(r"Exception Info:[\s\S]*?Address:\s*([0-9a-fA-F]+)", text)
    out.append(
        "{}: {}, address 0x{}".format(
            Path(report_path).name,
            exc_type.group(1).strip() if exc_type else "?",
            exc_addr.group(1).lstrip("0") or "0" if exc_addr else "?",
        )
    )
    crashed = text.split("Crashed Thread Info:", 1)[-1].split("Thread Report:", 1)[0]
    frames = re.findall(r"(PC|LR|ReturnAddress\[\d+\]):\s+[0-9a-fA-F]+ \((\S+) \+ (0x[0-9a-fA-F]+)\)", crashed)
    if not frames:
        return out
    module = frames[0][1]
    elf = REPO / "bin" / (f"{module}.arm64")
    if not elf.exists():
        out.append(f"  (no {elf.name} to symbolize with)")
        return out
    elf_stamp = build_stamp(elf)
    if expected_stamp and elf_stamp != expected_stamp:
        out.append(f"  WARNING: {elf.name} is build {elf_stamp}, the run used {expected_stamp}; symbols may be wrong")
    addr2line = devkit_tool(cfg, "devkitA64/bin/aarch64-none-elf-addr2line")
    # Return addresses point after the call; step back one instruction so the call line is reported.
    offsets = [int(off, 16) - (4 if kind.startswith("Return") else 0) for kind, _, off in frames]
    result = subprocess.run(
        [str(addr2line), "-f", "-C", "-i", "-p", "-e", str(elf)] + [f"0x{o:x}" for o in offsets],
        capture_output=True,
        text=True,
        errors="replace",
    )
    # addr2line prints one line per address plus "(inlined by)" continuation lines.
    groups = []
    for line in result.stdout.splitlines():
        if line.strip().startswith("(inlined by)") and groups:
            groups[-1].append(line.strip())
        else:
            groups.append([line.strip()])

    def short(line):
        return line.replace(str(REPO) + "/", "").replace(str(REPO) + "\\", "").replace("./", "")

    for (kind, _, off), group in zip(frames, groups):
        out.append(f"  {kind:<17} +{off}  {short(group[0])}")
        for inl in group[1:3]:
            out.append(f"  {'':<17} {' ' * (len(off) + 1)}  {short(inl)}")
    return out


# --- device state and recovery ------------------------------------------------------------------------------


def device_state(cfg, bot):
    title = bot.title()
    if not title:
        return "home", title
    if ftp_up(cfg):
        return "menu", title
    return "app", title


def ftp_on(bot):
    """Turns Sphaira's FTP server on through its menu: Y -> Network -> FTP -> Enable, then back out."""
    log("turning Sphaira's FTP on through its menu")
    for step, wait in (
        ("Y", 0.8),
        ("DDOWN", 0.4),
        ("A", 0.8),
        ("A", 0.8),
        ("A", 0.5),
        ("B", 0.4),
        ("B", 0.4),
        ("B", 1.0),
    ):
        bot.click(step)
        time.sleep(wait)


def kill_app(bot):
    """Closes the running application: HOME, then X (close) and A (confirm, "Close" is preselected).

    HOME needs a held press; a 50 ms click is not always seen. If HOME is missed anyway, X and A reach the
    application as ordinary input, so the result is checked and the sequence tried once more."""
    log("closing the running application")
    for attempt in range(2):
        if not bot.title():
            return True
        bot.hold(["HOME"], 250)
        time.sleep(1.5)
        bot.click("X")
        time.sleep(1.2)
        bot.click("A")
        for _ in range(8):
            time.sleep(0.5)
            if not bot.title():
                return True
    log("the application is still running")
    return False


def recover(cfg, bot, shots_dir=None, game_running=False):
    """Brings the console back to Sphaira with FTP up. Returns True on success."""
    tried_ftp = False
    for attempt in range(10):
        state, title = device_state(cfg, bot)
        if shots_dir is not None:
            try:
                bot.shot(Path(shots_dir) / f"recover-{attempt:02d}-{state}.jpg")
            except OSError:
                pass
        if state == "menu":
            bot.detach()
            log("console is in Sphaira, FTP up")
            return True
        if state == "home":
            # Dismisses the "software was closed" dialog, or starts the first tile (the Sphaira shortcut).
            log("no application running; pressing A")
            bot.click("A")
            time.sleep(4)
            continue
        if title != cfg["menu_title_id"]:
            log(f"unexpected application {title} is running; not touching it")
            return False
        if game_running:
            kill_app(bot)
            game_running = False
        elif not tried_ftp:
            # Sphaira may still be starting; toggling an enabled server would turn it off.
            if any(time.sleep(1) or ftp_up(cfg) for _ in range(8)):
                continue
            ftp_on(bot)
            tried_ftp = True
            time.sleep(2)
        else:
            kill_app(bot)
    log(f"recovery failed; screenshots in {shots_dir}")
    return False


# --- runs ----------------------------------------------------------------------------------------------------


class Run:
    def __init__(self, cfg, project, bot, label):
        self.cfg, self.project, self.bot = cfg, project, bot
        self.dir = OUT_DIR / "runs" / (f"{now_stamp()}-{label}")
        self.dir.mkdir(parents=True, exist_ok=True)
        self.log_path = self.dir / "nxlink.log"
        self.proc = None
        self.log_file = None
        self.started = time.time()
        self.outcome = None
        self.expect_crash = False
        self.shot_count = 0
        # None until the device has been listed; reports are only collected against a real snapshot.
        self.crash_reports_before = None
        (OUT_DIR / "last_run.txt").write_text(str(self.dir))

    def snapshot_crash_reports(self):
        f = ftp_connect(self.cfg)
        self.crash_reports_before = {n for n, _, _, _ in ftp_list(f, "/atmosphere/crash_reports")}
        f.quit()

    # Live log helpers.
    def text(self):
        try:
            return self.log_path.read_bytes().decode("utf-8", errors="replace")
        except OSError:
            return ""

    def alive(self):
        return self.proc is not None and self.proc.poll() is None

    def note(self, msg):
        log(msg)
        with open(self.dir / "steps.txt", "a", encoding="utf-8") as f:
            f.write(f"{time.time() - self.started:7.1f}s  {msg}\n")

    def shot(self, name=None):
        self.shot_count += 1
        path = self.dir / f"{self.shot_count:02d}-{name or 'shot'}.jpg"
        self.bot.shot(path)
        self.note(f"screenshot {path.name}")
        return path

    def launch(self, args, timeout=180):
        state, _ = device_state(self.cfg, self.bot)
        if state != "menu" and not recover(self.cfg, self.bot, self.dir):
            raise RuntimeError("console is not in Sphaira")
        if self.crash_reports_before is None:
            self.snapshot_crash_reports()
        nro = repo_path(self.project["nro"])
        remote_dir = self.project["remote_dir"].strip("/")
        # nxlink's -p is relative to sdmc:/switch/ (Sphaira, like hbmenu).
        rel = remote_dir[len("switch/") :] if remote_dir.startswith("switch/") else "../" + remote_dir
        nxlink = devkit_tool(self.cfg, "tools/bin/nxlink")
        # Engine arguments only reach the game through --args (one string, split on spaces); args.txt next to the
        # .nro still applies on top.
        cmd = [str(nxlink), "-a", self.cfg["host"], "-s", "-p", rel + "/" + nro.name]
        if args:
            cmd += ["--args", " ".join(args)]
        cmd.append(str(nro))
        self.note("launch {} (build {}) {}".format(nro.name, build_stamp(nro), " ".join(args)))
        for attempt in range(2):
            if self.log_file is not None:
                self.log_file.close()
            self.log_file = open(self.log_path, "ab")
            self.proc = subprocess.Popen(cmd, stdout=self.log_file, stderr=subprocess.STDOUT)
            deadline = time.time() + timeout
            while time.time() < deadline:
                text = self.text()
                if "Switch: run at" in text or "Switch: booting" in text:
                    self.note("game started (%.0fs after launch)" % (time.time() - self.started))
                    return
                if not self.alive():
                    break
                time.sleep(0.5)
            if self.alive():
                self.proc.kill()
            self.note(f"nxlink did not start the game (attempt {attempt + 1})")
            if not recover(self.cfg, self.bot, self.dir):
                break
        raise RuntimeError(f"launch failed; see {self.log_path}")

    def wait(self, seconds):
        end = time.time() + seconds
        while time.time() < end:
            if not self.alive():
                return False
            time.sleep(0.25)
        return True

    def wait_text(self, pattern, timeout):
        rx = re.compile(pattern)
        end = time.time() + timeout
        while time.time() < end:
            if rx.search(self.text()):
                return True
            if not self.alive():
                return False
            time.sleep(0.5)
        return False

    def wait_exit(self, timeout):
        end = time.time() + timeout
        while time.time() < end and self.alive():
            time.sleep(0.5)
        return not self.alive()

    def quit_game(self):
        # The port's quit combination: Plus + Minus.
        self.note("quit (Plus + Minus)")
        self.bot.hold(["PLUS", "MINUS"], 400)
        if not self.wait_exit(25):
            self.note("game did not exit; closing it from the HOME menu")
            kill_app(self.bot)
            self.wait_exit(10)

    def finish(self, recover_console=True):
        if self.alive():
            self.proc.kill()
        if self.log_file is not None:
            self.log_file.close()
        if recover_console:
            if not recover(self.cfg, self.bot, self.dir):
                self.outcome = (self.outcome or "") + " (console not recovered)"
        self.collect()
        self.summarize()

    def collect(self):
        if not ftp_up(self.cfg):
            self.note("FTP down; device logs not collected")
            return
        f = ftp_connect(self.cfg)
        logs = self.project["remote_dir"].rstrip("/") + "/logs"
        for name, is_dir, _, _ in ftp_list(f, logs):
            if not is_dir and name.endswith(".log"):
                try:
                    ftp_pull(f, logs + "/" + name, self.dir / "device" / name)
                except ftplib.Error as e:
                    self.note(f"could not fetch {name}: {e}")
        for name, _, _, _ in ftp_list(f, "/atmosphere/crash_reports") if self.crash_reports_before is not None else []:
            if name not in self.crash_reports_before and name.endswith(".log"):
                ftp_pull(f, "/atmosphere/crash_reports/" + name, self.dir / "crash_reports" / name)
                self.note(f"new crash report {name}")
        f.quit()

    def summarize(self):
        text = self.text()
        lines = text.splitlines()
        markers = [m.group(1) for line in lines for m in [MARKER_RE.search(line)] if m]
        problems = []
        for line in lines:
            if PROBLEM_RE.search(line) and line not in problems:
                problems.append(line)
        expected = " (expected)" if self.expect_crash and self.outcome == "crashed" else ""
        reported = ", with an Atmosphere crash report" if (self.dir / "crash_reports").exists() else ""
        out = [
            f"run: {self.dir.name}",
            "project: {}, build {}".format(self.project["name"], build_stamp(repo_path(self.project["nro"]))),
            f"outcome: {self.outcome}{expected}{reported}",
            f"duration: {time.time() - self.started:.0f}s, {len(lines)} log lines",
        ]
        if markers:
            out.append("markers: " + " | ".join(markers))
        if problems:
            out.append("problems (first 25):")
            out += ["  " + p[:300] for p in problems[:25]]
        if self.outcome == "crashed":
            out.append("last 15 log lines:")
            out += ["  " + line[:300] for line in lines[-15:]]
        crash_dir = self.dir / "crash_reports"
        if crash_dir.exists():
            stamp = build_stamp(repo_path(self.project["nro"]))
            for report in sorted(crash_dir.iterdir()):
                out += symbolize_crash_report(self.cfg, report, stamp)
        out.append(f"files: {self.dir}")
        summary = "\n".join(out)
        (self.dir / "summary.txt").write_text(summary + "\n", encoding="utf-8")
        print(summary)


def parse_scenario(path):
    steps = []
    for number, raw in enumerate(Path(path).read_text(encoding="utf-8").splitlines(), 1):
        words = shlex.split(raw, comments=True, posix=True)
        if words:
            steps.append((number, words))
    return steps


def run_steps(run, steps, launch_args):
    """Executes scenario steps. Sets run.outcome to exited, crashed, completed or failed."""
    bot = run.bot
    launched = False
    for number, words in steps:
        op, a = words[0], words[1:]
        if launched and not run.alive():
            break
        run.note(f"step {number}: {' '.join(words)}")
        if op == "launch":
            run.launch(launch_args + a)
            launched = True
        elif op == "wait":
            run.wait(float(a[0]))
        elif op == "wait_text":
            if not run.wait_text(a[0], float(a[1]) if len(a) > 1 else 60):
                if run.alive():
                    run.note(f"timed out waiting for /{a[0]}/")
                    run.outcome = "timeout"
                    return
        elif op == "wait_exit":
            run.wait_exit(float(a[0]) if a else 60)
        elif op == "expect_crash":
            run.expect_crash = True
        elif op == "shot":
            run.shot(a[0] if a else None)
        elif op == "click":
            for b in a:
                bot.click(b)
        elif op == "press":
            bot.press(a[0])
        elif op == "release":
            bot.release(a[0])
        elif op == "hold":
            bot.hold(a[:-1], int(a[-1]))
        elif op == "stick":
            bot.stick(a[0], a[1], a[2])
        elif op == "touch":
            bot.touch(int(a[0]), int(a[1]))
        elif op == "touch_hold":
            bot.touch_hold(int(a[0]), int(a[1]), int(a[2]))
        elif op == "drag":
            bot.drag(a)
        elif op == "quit":
            run.quit_game()
        else:
            raise SystemExit(f"line {number}: unknown step '{op}'")
    if launched and run.alive():
        run.outcome = "completed"
        run.shot("end")
        run.quit_game()
    elif launched:
        time.sleep(2)
        state, _ = device_state(run.cfg, bot)
        # A crash leaves no application running (the "software was closed" dialog); an exit returns to Sphaira.
        run.outcome = "crashed" if state == "home" else "exited"
        try:
            run.shot("after-exit")
        except OSError:
            pass
    else:
        run.outcome = "no launch step"


# --- commands ------------------------------------------------------------------------------------------------


def cmd_init(cfg, args):
    """Records the console's address and the running title (Sphaira) as the one recovery relaunches."""
    cfg["host"] = args.host
    try:
        bot = Bot(cfg)
        version = bot.ask("getVersion")
        title = bot.title()
    except OSError as e:
        port = cfg["botbase_port"]
        sys.exit(f"sys-botbase does not answer on {args.host}:{port} ({e}); is it installed and the console rebooted?")
    if not title:
        sys.exit("no application is running; open Sphaira (from its HOME menu shortcut) and run init again")
    if not ftp_up(cfg):
        port = cfg["ftp_port"]
        sys.exit(f"Sphaira's FTP does not answer on port {port}; enable it (Y > Network > FTP) and run init again")
    cfg["menu_title_id"] = title
    save_config(cfg)
    print(f"sys-botbase {version}, Sphaira title {title}, FTP up; saved {CONFIG_PATH}")
    nxlink = devkit_tool(cfg, "tools/bin/nxlink")
    if not nxlink.exists():
        print(f'warning: {nxlink} not found; set DEVKITPRO or "devkitpro" in sw.json')


def cmd_state(cfg, args):
    bot = Bot(cfg)
    state, title = device_state(cfg, bot)
    print("state: {}  title: {}{}".format(state, title or "-", " (Sphaira)" if title == cfg["menu_title_id"] else ""))


def cmd_shot(cfg, args):
    path = Path(args.out) if args.out else OUT_DIR / "shots" / (now_stamp() + ".jpg")
    Bot(cfg).shot(path)
    print(path)


def cmd_input(cfg, args):
    bot = Bot(cfg)
    a = args.values
    if args.command == "click":
        for b in a:
            bot.click(b)
    elif args.command == "hold":
        bot.hold(a[:-1], int(a[-1]))
    elif args.command == "press":
        bot.press(a[0])
    elif args.command == "release":
        bot.release(a[0])
    elif args.command == "stick":
        bot.stick(a[0], a[1], a[2])
    elif args.command == "touch":
        bot.touch(int(a[0]), int(a[1]))
    elif args.command == "touch-hold":
        bot.touch_hold(int(a[0]), int(a[1]), int(a[2]))
    elif args.command == "drag":
        bot.drag(a)
    elif args.command == "detach":
        bot.detach()
    time.sleep(0.2)
    bot.close()


def cmd_push(cfg, args):
    project = get_project(cfg, args.project, args)
    dest = args.dest or project["remote_dir"]
    f = ftp_connect(cfg)
    for p in args.files:
        ftp_push(f, p, dest.rstrip("/") + "/" + Path(p).name)
    f.quit()


def cmd_ls(cfg, args):
    f = ftp_connect(cfg)
    for name, is_dir, size, mtime in ftp_list(f, args.path):
        print(f"{'d' if is_dir else '-'} {size:12d}  {mtime}  {name}")
    f.quit()


def cmd_rm(cfg, args):
    f = ftp_connect(cfg)
    for path in map(rpath, args.paths):
        parent, name = path.rstrip("/").rsplit("/", 1)
        entry = [e for e in ftp_list(f, parent or "/") if e[0] == name]
        if not entry:
            log(f"{path} does not exist")
            continue
        if entry[0][1]:
            ftp_rmtree(f, path)
        else:
            f.delete(path)
        log(f"removed {path}")
    f.quit()


def cmd_pull(cfg, args):
    project = get_project(cfg, args.project, args)
    out = Path(args.out) if args.out else OUT_DIR / "pulled" / now_stamp()
    f = ftp_connect(cfg)
    logs = project["remote_dir"].rstrip("/") + "/logs"
    for name, is_dir, size, _ in ftp_list(f, logs):
        if not is_dir:
            ftp_pull(f, logs + "/" + name, out / name)
            print(f"{out / name} ({size} bytes)")
    f.quit()


def cmd_ftp_on(cfg, args):
    bot = Bot(cfg)
    if ftp_up(cfg):
        print("FTP already up")
        return
    state, title = device_state(cfg, bot)
    if title != cfg["menu_title_id"]:
        sys.exit(f"Sphaira is not running (state {state})")
    ftp_on(bot)
    time.sleep(2)
    print("FTP up" if ftp_up(cfg) else "FTP still down")


def cmd_kill(cfg, args):
    kill_app(Bot(cfg))
    cmd_state(cfg, args)


def cmd_recover(cfg, args):
    shots = OUT_DIR / "recover" / now_stamp()
    sys.exit(0 if recover(cfg, Bot(cfg), shots) else 1)


def tool_env(cfg):
    env = dict(os.environ)
    for venv_bin in (REPO / ".venv" / "Scripts", REPO / ".venv" / "bin"):
        if venv_bin.exists():
            env["PATH"] = str(venv_bin) + os.pathsep + env.get("PATH", "")
    env["DEVKITPRO"] = cfg["devkitpro"]
    env["GODOT_SWITCH_BAKE_TOOL"] = str(REPO / "platform" / "switch" / "tools" / "dksh_bake.py")
    return env


def engine_hash(path):
    """The commit hash compiled into a binary (VERSION_HASH): the newest of the last commits found in it."""
    try:
        data = Path(path).read_bytes()
    except OSError:
        return None
    result = subprocess.run(["git", "log", "-200", "--format=%H"], cwd=REPO, capture_output=True, text=True)
    for commit in result.stdout.split():
        if commit.encode() in data:
            return commit
    return None


def find_editor():
    """The editor build in bin/ that does the exporting (not the small Windows console launcher)."""
    editors = [p for p in REPO.glob("bin/godot.*.editor.*") if p.suffix in (".exe", "") and ".console." not in p.name]
    return editors[0] if editors else None


def check_engine_hashes(template):
    """Shader caches are keyed on the engine's commit hash: an editor and a template built at different commits
    bake shaders the template cannot find, and every shader then falls back to a runtime compile that does not
    exist on the console (a black screen). Committing changes the hash, so the editor needs rebuilding after one."""
    editor = find_editor()
    if editor is None:
        sys.exit("no editor build in bin/ (run `sw build --target editor`)")
    editor_hash, template_hash = engine_hash(editor), engine_hash(template)
    if editor_hash != template_hash:
        sys.exit(
            f"the editor was built at commit {str(editor_hash)[:10]} and the template at {str(template_hash)[:10]}: "
            "the exported shaders would not match. Rebuild the older one (`sw build --target editor` or `sw build`)."
        )


def build_editor(cfg):
    """The host editor, which does the exporting and bakes the shaders."""
    for p in [REPO / "modules" / "modules_enabled.gen.h", REPO / "modules" / "register_module_types.gen.cpp"]:
        p.unlink(missing_ok=True)
    for p in (REPO / "bin" / "obj" / "modules").glob("register_module_types.gen.*.o"):
        p.unlink()
    env = tool_env(cfg)
    if sys.platform == "win32":
        # SCons picks MinGW from an MSYS environment; through PowerShell so the venv's Python is the one used.
        env["MSYSTEM"] = "MINGW64"
        python = str(Path(sys.executable))
        cmd = ["powershell", "-NoProfile", "-Command", f"cd '{REPO}'; & '{python}' -m SCons debug_symbols=no winrt=no"]
    else:
        cmd = [sys.executable, "-m", "SCons", "debug_symbols=no", "-j8"]
    return cmd, env


def cmd_build(cfg, args):
    OUT_DIR.mkdir(parents=True, exist_ok=True)
    if args.target == "editor":
        cmd, env = build_editor(cfg)
        log_path = OUT_DIR / "build-editor.log"
        log("building the editor")
        with open(log_path, "wb") as out:
            rc = subprocess.call(cmd, cwd=REPO, env=env, stdout=out, stderr=subprocess.STDOUT)
        editor = find_editor()
        print(
            f"build exit {rc}, {editor.name if editor else 'no editor'} at commit "
            f"{str(engine_hash(editor))[:10] if editor else '-'} (log {log_path})"
        )
        sys.exit(rc)
    for p in [REPO / "modules" / "modules_enabled.gen.h", REPO / "modules" / "register_module_types.gen.cpp"]:
        p.unlink(missing_ok=True)
    for p in (REPO / "bin" / "obj" / "modules").glob("register_module_types.gen.*.o"):
        p.unlink()
    cmd = [sys.executable, "-m", "SCons", "platform=switch", "target=" + args.target, "debug_symbols=yes", "-j8"]
    log(f"building {args.target}")
    log_path = OUT_DIR / (f"build-{args.target}.log")
    with open(log_path, "wb") as out:
        rc = subprocess.call(cmd, cwd=REPO, env=tool_env(cfg), stdout=out, stderr=subprocess.STDOUT)
    lines = log_path.read_text(errors="replace").splitlines()
    errors = [line for line in lines if "error:" in line or "Switch: linking" in line]
    print("\n".join(errors[:20]))
    nro = REPO / "bin" / (f"godot.switch.{args.target}.arm64.nro")
    print(
        f"build exit {rc}, {nro.name} built {build_stamp(nro)} at commit {str(engine_hash(nro))[:10]} (log {log_path})"
    )
    sys.exit(rc)


def cmd_export(cfg, args):
    project = get_project(cfg, args.project, args)
    project_dir = repo_path(project["project_dir"])
    nro = repo_path(project["nro"])
    if args.clean:
        shutil.rmtree(project_dir / ".godot" / "exported", ignore_errors=True)
    nro.parent.mkdir(parents=True, exist_ok=True)
    check_engine_hashes(REPO / "bin" / "godot.switch.template_release.arm64.nro")
    # The editor next to the template (shader caches are keyed on the engine version); Windows' console build
    # keeps the output on stdout.
    editors = sorted(REPO.glob("bin/godot.*.editor.*"), key=lambda p: (".console." not in p.name, p.suffix == ".pdb"))
    editors = [p for p in editors if p.suffix in (".exe", "") or p.name.endswith((".x86_64", ".arm64"))]
    editor = editors[0]
    cmd = [
        str(editor),
        "--rendering-method",
        "mobile",
        "--rendering-driver",
        "d3d12",
        "--path",
        str(project_dir),
        "--export-release",
        project["preset"],
        str(nro),
    ]
    log_path = OUT_DIR / ("export-{}.log".format(project["name"]))
    OUT_DIR.mkdir(parents=True, exist_ok=True)
    before = nro.stat().st_mtime if nro.exists() else 0
    log("exporting {}".format(project["name"]))
    with open(log_path, "wb") as out:
        rc = subprocess.call(cmd, env=tool_env(cfg), stdout=out, stderr=subprocess.STDOUT)
    fresh = nro.exists() and nro.stat().st_mtime > before
    written = "written" if fresh else "NOT rewritten"
    print(f"export exit {rc}, {nro.name} {written}, template build {build_stamp(nro)} (log {log_path})")
    sys.exit(0 if rc == 0 and fresh else 1)


def start_run(cfg, args, steps, label):
    project = get_project(cfg, args.project, args)
    bot = Bot(cfg)
    run = Run(cfg, project, bot, label)
    try:
        if not args.no_deploy:
            state, _ = device_state(cfg, bot)
            if state != "menu" and not recover(cfg, bot, run.dir):
                raise RuntimeError("console is not in Sphaira")
            run.snapshot_crash_reports()
            deploy_pck(cfg, project)
        run_steps(run, steps, args.args)
    except (RuntimeError, OSError, ftplib.Error) as e:
        run.note(f"error: {e}")
        run.outcome = run.outcome or "failed"
    except KeyboardInterrupt:
        run.outcome = "interrupted"
    finally:
        run.finish(recover_console=not args.no_recover)
        bot.close()


def cmd_launch(cfg, args):
    steps = [(0, ["launch"]), (0, ["wait_exit", str(args.timeout)])]
    start_run(cfg, args, steps, get_project(cfg, args.project, args)["name"])


def cmd_run(cfg, args):
    scenario = Path(args.scenario)
    if not scenario.exists():
        scenario = LOCAL_DIR / "scenarios" / args.scenario
    if not scenario.exists():
        sys.exit("no scenario {} (looked in the current folder and {})".format(args.scenario, LOCAL_DIR / "scenarios"))
    label = "{}-{}".format(get_project(cfg, args.project, args)["name"], scenario.stem)
    start_run(cfg, args, parse_scenario(scenario), label)


def cmd_last(cfg, args):
    last = OUT_DIR / "last_run.txt"
    if not last.exists():
        sys.exit("no runs yet")
    print((Path(last.read_text().strip()) / "summary.txt").read_text(encoding="utf-8"))


def main():
    cfg = load_config()
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="command", required=True)

    p = sub.add_parser("init", help="first-time setup, with Sphaira open on the console")
    p.add_argument("host", help="the console's IP address")
    p.set_defaults(fn=cmd_init)
    sub.add_parser("state", help="application running and whether Sphaira's FTP answers").set_defaults(fn=cmd_state)
    p = sub.add_parser("shot", help="screenshot to bin/sw/shots/ (or --out)")
    p.add_argument("--out")
    p.set_defaults(fn=cmd_shot)
    for name, usage in (
        ("click", "BUTTON..."),
        ("hold", "BUTTON... MS"),
        ("press", "BUTTON"),
        ("release", "BUTTON"),
        ("stick", "L|R X Y (-1..1)"),
        ("touch", "X Y (1280x720)"),
        ("touch-hold", "X Y MS"),
        ("drag", "X1 Y1 X2 Y2 ..."),
        ("detach", ""),
    ):
        p = sub.add_parser(name, help=usage or "disconnect the virtual controller")
        p.add_argument("values", nargs="*")
        p.set_defaults(fn=cmd_input)
    p = sub.add_parser("push", help="upload files to the project's folder (or --dest)")
    p.add_argument("files", nargs="+")
    p.add_argument("--project")
    p.add_argument("--nro", help="instead of a profile: the game's .nro (its folder is --remote)")
    p.add_argument("--remote", help="the game's folder on the SD card, e.g. /switch/mygame")
    p.add_argument("--dest")
    p.set_defaults(fn=cmd_push)
    p = sub.add_parser("ls", help="list a device folder")
    p.add_argument("path", nargs="?", default="/switch")
    p.set_defaults(fn=cmd_ls)
    p = sub.add_parser("rm", help="delete device files or folders (recursive)")
    p.add_argument("paths", nargs="+")
    p.set_defaults(fn=cmd_rm)
    p = sub.add_parser("pull", help="fetch the project's device log folder")
    p.add_argument("--project")
    p.add_argument("--nro", help="instead of a profile: the game's .nro")
    p.add_argument("--remote", help="the game's folder on the SD card")
    p.add_argument("--out")
    p.set_defaults(fn=cmd_pull)
    sub.add_parser("ftp-on", help="turn Sphaira's FTP on through its menu").set_defaults(fn=cmd_ftp_on)
    sub.add_parser("kill", help="close the running application from the HOME menu").set_defaults(fn=cmd_kill)
    sub.add_parser("recover", help="bring the console back to Sphaira with FTP up").set_defaults(fn=cmd_recover)
    p = sub.add_parser("build", help="build a Switch template, or the host editor (--target editor)")
    p.add_argument("--target", default="template_release", help="template_release, template_debug or editor")
    p.set_defaults(fn=cmd_build)
    p = sub.add_parser("export", help="export a project with the editor in bin/")
    p.add_argument("project", nargs="?")
    p.add_argument("--clean", action="store_true", help="delete .godot/exported first (needed after baker changes)")
    p.set_defaults(fn=cmd_export)
    for name, fn in (("launch", cmd_launch), ("run", cmd_run)):
        p = sub.add_parser(name, help="send, start and watch the game" if name == "launch" else "run a scenario file")
        if name == "launch":
            p.add_argument("project", nargs="?")
            p.add_argument("--timeout", type=float, default=120, help="seconds to let the game run, then quit it")
        else:
            p.add_argument("scenario")
            p.add_argument("--project")
        p.add_argument("--nro", help="instead of a profile: the .nro to send (its .pck sits next to it)")
        p.add_argument("--remote", help="with --nro: the folder on the SD card (default /switch/<nro name>)")
        p.add_argument("--no-deploy", action="store_true", help="do not upload the .pck")
        p.add_argument("--no-recover", action="store_true", help="leave the console as it is afterwards")
        p.add_argument("args", nargs="*", help="engine arguments (after --)")
        p.set_defaults(fn=fn)
    sub.add_parser("last", help="print the last run's summary").set_defaults(fn=cmd_last)

    args = ap.parse_args()
    if args.fn not in (cmd_init, cmd_build, cmd_export, cmd_last):
        require_console(cfg)
    args.fn(cfg, args)


if __name__ == "__main__":
    main()
