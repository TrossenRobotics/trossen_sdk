#!/usr/bin/env python3
"""Fullscreen operator app for Rivet data collection with the SDK recorder, for non-technical operators.

Same screens and Glide buttons as ~/rivet_collection_app; the recorder is trossen_rivet, which
writes one MCAP file per episode.

Pages, one decision each:
  HOME      session status, START NEW SESSION, RESTART CAMERAS, USB stick with an EJECT button
  LIFT      the lift moves to the middle at the start: animation of the arms hitting a table, then
            NOTHING IN THE WAY or HOW TO MOVE THE ROBOT
  MOVE      FlySky remote animation (power on, all switches up, joysticks) and driving back to a safe spot
  1 WHO     tap your name (people in config.yaml)
  2 TASK    pick the task (tasks in config.yaml) and PRACTICE (recorded, then deleted) or REAL DATA;
            the task list scrolls (drag it) when it is taller than the space on screen
  3 COUNT   how many episodes (episode_choices per task in config.yaml)
  4 SAFETY  the robot will move: checklist, Glide buttons; TV camera view (OFF, ALL, HEAD, WRISTS) when
            config.yaml has camera_view; handle haptics (OFF, ON: the task's tuned profile) when it has haptics;
            YES, START
  TUNE      (HOME, TUNE HAPTICS) pick a task, then a practice session in which the wrist buzz and the
            gripper push of each Glide are tuned live: QUIET measures the noise, MARK takes the spare Glide
            button's two presses as where the feel should start and be strongest, FIND LIMIT raises the
            gripper push until it chatters and keeps half; SAVE FOR TASK stores the task's profile, which
            the SAFETY page's haptics ON then uses (haptics_tuning.py)
  LIVE      big status while a session runs; during a reset a SKIP RESET button starts the next episode;
            while an episode records, the records per second of every camera, arm, Glide and base stream;
            with the TV view on, buttons that switch the TV layout
HOME and LIVE also show the session's known errors (camera, arm, bumper, ...) in plain words, and an
episode the recorder failed as "EPISODE n FAILED".
Finished real sessions move to the USB stick automatically (copy, byte check, delete from the robot).
Ending an episode early, re-recording and stopping also work from the left Glide buttons.
SKIP RESET sends SIGUSR1 to the recorder, which ends its reset.
Camera failures (a camera did not open, grab() failed, or a camera stream reads 0 records per second)
are recovered without a power cycle. The recorder ends the session itself once a camera has sent no
frames for session.camera_stall_timeout in the robot config, and fails the episode: it keeps the file as
<id>.mcap.failed, out of the dataset, and prints "[session] episode <n> FAILED: ...". If it is still
running CAMERA_STOP_AFTER_S after the failures began and they have not cleared, the app stops it with
SIGINT, which saves the episode as Ctrl+C does. With failed cameras the stop can hang
(ZedPushProducer::stop() waits for a camera thread stuck in grab()), so a session with camera failures
that is still stopping KILL_AFTER_S after the stop began is ended with SIGKILL. Its last episode's MCAP
then has no footer; the app notes in the session log and on screen that it needs `mcap recover`. Once the
recorder has exited, the app restarts the camera service (nvargus-daemon and zed_x_daemon) and checks
that the ZED SDK lists every camera in the robot config again. RESTART CAMERAS on HOME does the same
restart by hand.

    DISPLAY=:0 python3 operator_app.py              # on the rig
    python3 operator_app.py --dry-run --size 540x960   # screen test: fake session, no robot
    python3 operator_app.py --dry-run --dry-camera-fault --size 540x960   # screen test of camera recovery
    python3 operator_app.py --dry-run --dry-camera-fault --dry-stop-hangs --size 540x960   # ... and the kill
"""

import argparse
import json
import os
import random
import re
import shutil
import signal
import subprocess
import tempfile
import threading
import time
import tkinter as tk
import traceback
import urllib.request
from datetime import datetime
from pathlib import Path

import yaml

import haptics_tuning as ht
from status_display import (COLORS, MAX_PROBLEMS, TEXT, Session, describe, newest_log, recorder_pids,
                            recorder_running, robot_names, stall_timeout)

HERE = Path(__file__).resolve().parent
POLL_MS = 250
USB_POLL_S = 2.0
GB_PER_HOUR = 49  # six 18 Mbps camera streams: both eyes of the head and wrist cameras
BG = "#2b2b2b"
PANEL = "#3a3a3a"
DISABLED = "#777777"
BLUE = "#1f5fbf"
ORANGE = "#e07000"
LIGHT = "#d0d0d0"
GREEN_TEXT, YELLOW_TEXT, RED_TEXT, GRAY_TEXT = "#7dff9a", "#ffd24d", "#ff8080", "#aaaaaa"
RATE_LOW = 0.9  # a stream below this share of its expected records per second shows yellow
DRAG_PX = 20  # in a scrolling list, a press that moves farther than this scrolls instead of pressing

# rivet-01's sudoers allows exactly this command without a password.
CAMERA_RESTART = ["sudo", "-n", "/usr/bin/systemctl", "restart", "nvargus-daemon", "zed_x_daemon"]
CAMERA_STOP_AFTER_S = 20  # the app stops a running session whose camera failures have lasted this long
CAMERA_QUIET_S = 5  # failures count as continuing while the newest one is at most this old
CAMERA_FIND_S = 40  # how long to wait for every camera to be listed again after the restart
# A normal stop takes about 5 s. A session with camera failures still stopping this long after the stop
# began is killed.
KILL_AFTER_S = 30
# Prints the serials of the ZED cameras that are connected and not opened by any process.
LIST_CAMERAS = ("import pyzed.sl as sl; print(' '.join(str(d.serial_number) for d in sl.Camera.get_device_list() "
                "if d.camera_state == sl.CAMERA_STATE.AVAILABLE))")

ANIM = HERE / "anim"
LIFT_CHECK = ["lift_check"]
MOVE_ROBOT = ["flysky", "drive_clear"]


def anim_frames(parts: list[str]) -> tuple[int, list[Path]]:
    """Frame files, one per tick, for animations in ANIM played one after another."""
    fps, frames = 10, []
    for part in parts:
        seq = json.loads((ANIM / part / "sequence.json").read_text())
        fps = seq["fps"]
        frames += [ANIM / part / f for f in seq["frames"]]
    return fps, frames


GLIDE_HELP = (
    "Left Glide buttons:\n"
    "RIGHT = end episode / skip reset\n"
    "LEFT = redo the episode\n"
    "hold TOP = stop the session"
)


CONFIG = HERE / "config.yaml"
# TV camera view: None is off, otherwise the receiver layout to show (see live_view_receiver.py).
VIEW_CHOICES = (None, "all", "head", "wrists")
VIEW_LABELS = {None: "OFF", "all": "ALL", "head": "HEAD", "wrists": "WRISTS"}
VIEW_KEYS = {"receiver": str, "receiver_port": int, "forward_port": int, "streams": list}
# The robot config plus this session's TV view and handle haptics, written by start() when either is on.
SESSION_ROBOT_CONFIG = HERE / "robot_config_session.json"
TUNE_EPISODE_S = 3600  # a tuning session is one practice episode of up to this long
GLIDE_BUTTON_NAMES = {0: "TOP", 1: "LEFT", 2: "BOTTOM", 3: "RIGHT"}
TASK_KEYS = {"id": str, "name": str, "text": str, "episode_s": int, "reset_s": int,
             "episode_choices": list, "default_episodes": int}


def load_config() -> dict:
    """Read and check config.yaml; raises ValueError naming the bad entry and how to fix it."""
    try:
        cfg = yaml.safe_load(CONFIG.read_text())
    except (OSError, yaml.YAMLError) as e:
        raise ValueError(f"config.yaml: cannot read it ({e}); fix the file next to operator_app.py") from e
    if not isinstance(cfg, dict):
        raise ValueError("config.yaml: expected keys collection_folder, practice_folder, recorder, "
                         "robot_config, people, tasks")
    for key in ("collection_folder", "practice_folder"):
        if not isinstance(cfg.get(key), str):
            raise ValueError(f"config.yaml: {key!r} is missing; set it to a folder such as ~/my_data")
        cfg[key] = str(Path(cfg[key]).expanduser())
    for key in ("recorder", "robot_config"):
        if not isinstance(cfg.get(key), str):
            raise ValueError(f"config.yaml: {key!r} is missing; set it to the trossen_rivet program and "
                             "its robot config")
        cfg[key] = str(Path(cfg[key]).expanduser())
    people = cfg.get("people")
    if not isinstance(people, list) or not people or not all(isinstance(n, (str, int)) for n in people):
        raise ValueError("config.yaml: 'people' must be a list with at least one name")
    cfg["people"] = [str(n).strip() for n in people]
    tasks = cfg.get("tasks")
    if not isinstance(tasks, list) or not tasks:
        raise ValueError("config.yaml: 'tasks' must be a list with at least one task")
    ids = set()
    for i, t in enumerate(tasks, 1):
        where = f"config.yaml: task {i} ({t.get('id', '?') if isinstance(t, dict) else t!r})"
        if not isinstance(t, dict):
            raise ValueError(f"{where}: expected id, name, text, episode_s, reset_s, ...")
        for key, kind in TASK_KEYS.items():
            if not isinstance(t.get(key), kind) or isinstance(t.get(key), bool):
                raise ValueError(f"{where}: {key!r} is missing or not a {kind.__name__}")
        if not re.fullmatch(r"[a-z0-9_]+", t["id"]) or t["id"] in ids:
            raise ValueError(f"{where}: id must be unique and use only a-z, 0-9 and _")
        ids.add(t["id"])
        choices = t["episode_choices"]
        if not choices or not all(isinstance(c, int) and c > 0 for c in choices):
            raise ValueError(f"{where}: episode_choices must be positive whole numbers, e.g. [1, 2, 3]")
        if t["default_episodes"] not in choices:
            raise ValueError(f"{where}: default_episodes {t['default_episodes']} is not in episode_choices")
        if t["episode_s"] <= 0 or t["reset_s"] < 0:
            raise ValueError(f"{where}: episode_s must be above 0 and reset_s 0 or more")
    view = cfg.get("camera_view")
    if view is not None:
        where = "config.yaml: camera_view"
        if not isinstance(view, dict):
            raise ValueError(f"{where}: expected {', '.join(VIEW_KEYS)}")
        unknown = sorted(set(view) - set(VIEW_KEYS))
        if unknown:
            raise ValueError(f"{where}: unknown key(s) {', '.join(unknown)}; valid keys: {', '.join(VIEW_KEYS)}")
        for key, kind in VIEW_KEYS.items():
            if not isinstance(view.get(key), kind) or isinstance(view.get(key), bool) or not view[key]:
                raise ValueError(f"{where}: {key!r} is missing or not a {kind.__name__}")
        if not all(0 < view[k] < 65536 for k in ("receiver_port", "forward_port")):
            raise ValueError(f"{where}: receiver_port and forward_port must be port numbers, e.g. 8091 and 8092")
        if not all(isinstance(c, str) for c in view["streams"]):
            raise ValueError(f"{where}: streams must list camera ids, e.g. [camera_main, camera_left]")
    haptics = cfg.get("haptics")
    if haptics is not None:
        shape = ("config.yaml: haptics must be {leaders: [<Glide arm ids>], marks: {<arm id>: <spare button bit>}}, "
                 "e.g. {leaders: [glide_left, glide_right], marks: {glide_left: 2, glide_right: 3}}")
        if not isinstance(haptics, dict) or not set(haptics) <= {"leaders", "marks"}:
            raise ValueError(shape)
        leaders = haptics.get("leaders")
        if not isinstance(leaders, list) or not leaders or not all(isinstance(a, str) for a in leaders):
            raise ValueError(shape)
        marks = haptics.setdefault("marks", {})
        if not isinstance(marks, dict) or not all(a in leaders and isinstance(b, int) and 0 <= b <= 3
                                                  for a, b in marks.items()):
            raise ValueError(shape + "; marks name leaders and a bit 0 to 3")
    return cfg


def usb_sticks() -> list[dict]:
    """Live, writable USB mounts under /media/$USER: mount point, device, label."""
    out = subprocess.run(["findmnt", "-rn", "-o", "TARGET,SOURCE"], capture_output=True, text=True).stdout
    sticks = []
    for line in out.splitlines():
        target, _, source = line.partition(" ")
        target = target.replace("\\x20", " ")
        if not target.startswith(f"/media/{os.environ.get('USER', 'trossen')}/") or not os.path.exists(source):
            continue  # a stick pulled without unmounting leaves a dead mount behind
        if subprocess.run(["timeout", "5", "test", "-w", target]).returncode != 0:
            continue
        label = subprocess.run(["lsblk", "-no", "LABEL", source], capture_output=True, text=True).stdout.strip()
        sticks.append({"target": target, "device": source, "label": label or Path(target).name})
    return sticks


def fmt_min(seconds: int) -> str:
    return f"{seconds // 60} min" if seconds % 60 == 0 else f"{seconds / 60:.1f} min"


def rate_text(rate: float | None, want: float | None) -> tuple[str, str]:
    """Text and color for one stream's records per second: red at 0, yellow below RATE_LOW of the
    expected rate, green otherwise, gray -- when unknown."""
    if rate is None:
        return "--", GRAY_TEXT
    text = f"{rate:.0f}" if rate >= 100 or rate == 0 else f"{rate:.1f}"
    if rate == 0:
        return text, RED_TEXT
    if want is not None and rate < RATE_LOW * want:
        return text, YELLOW_TEXT
    return text, GREEN_TEXT


def available_cameras() -> set[str]:
    """Serials of the ZED cameras listed as available. The listing runs in its own process, so a hung
    camera stack cannot freeze the screen."""
    try:
        r = subprocess.run(["python3", "-c", LIST_CAMERAS], capture_output=True, text=True, timeout=20)
    except subprocess.TimeoutExpired:
        return set()
    return set(r.stdout.split())


def restart_camera_service(serials: list[str]) -> list[str]:
    """Restart nvargus-daemon and zed_x_daemon, then wait up to CAMERA_FIND_S for every serial to be
    listed. Returns the serials still missing. Raises RuntimeError if the restart command fails."""
    try:
        r = subprocess.run(CAMERA_RESTART, capture_output=True, text=True, timeout=60)
    except (OSError, subprocess.TimeoutExpired) as e:
        raise RuntimeError(str(e)) from e
    if r.returncode != 0:
        raise RuntimeError((r.stderr or r.stdout).strip() or f"exit status {r.returncode}")
    deadline = time.monotonic() + CAMERA_FIND_S
    missing = list(serials)
    while missing and time.monotonic() < deadline:
        time.sleep(3)
        found = available_cameras()
        missing = [s for s in serials if s not in found]
    return missing


# Robot config for DryRun, with rivet-01's cameras, producers and poll rates.
DRY_ROBOT = {
    "hardware": {
        "cameras": [{"id": "camera_main", "serial_number": "57315038", "fps": 30, "capture_right": True},
                    {"id": "camera_left", "serial_number": "90990657", "fps": 30, "capture_right": True},
                    {"id": "camera_right", "serial_number": "94329042", "fps": 30, "capture_right": True}],
        "arms": {"follower_left": {"ip_address": "192.168.1.5"}, "follower_right": {"ip_address": "192.168.1.4"},
                 "glide_left": {"ip_address": "192.168.1.3"}, "glide_right": {"ip_address": "192.168.1.2"}},
    },
    "session": {"camera_stall_timeout": 3.0},
    "producers": [
        {"type": "trossen_arm", "stream_id": "follower_left", "poll_rate_hz": 120.0},
        {"type": "trossen_arm", "stream_id": "follower_right", "poll_rate_hz": 120.0},
        {"type": "trossen_arm", "stream_id": "glide_left", "poll_rate_hz": 240.0},
        {"type": "trossen_arm", "stream_id": "glide_right", "poll_rate_hz": 240.0},
        {"type": "trossen_base", "stream_id": "trossen_base", "poll_rate_hz": 30.0},
        {"type": "trossen_base_imu", "stream_id": "trossen_base_imu", "poll_rate_hz": 100.0},
        {"type": "zed_camera", "hardware_id": "camera_main", "stream_id": "camera_main", "poll_rate_hz": 30.0},
        {"type": "zed_camera", "hardware_id": "camera_left", "stream_id": "camera_left", "poll_rate_hz": 30.0},
        {"type": "zed_camera", "hardware_id": "camera_right", "stream_id": "camera_right", "poll_rate_hz": 30.0},
        {"type": "teleop_command", "stream_id": "follower_left_command", "poll_rate_hz": 120.0},
        {"type": "teleop_command", "stream_id": "follower_right_command", "poll_rate_hz": 120.0},
        {"type": "teleop_command", "stream_id": "trossen_base_command", "poll_rate_hz": 60.0},
        {"type": "host_health", "stream_id": "host_health", "poll_rate_hz": 1.0},
        {"type": "log_capture", "stream_id": "session"},
    ],
}
# Records per second DryRun reports for each stream.
DRY_RATES = {"camera_left": 30.0, "camera_left_right": 30.0, "camera_main": 30.0, "camera_main_right": 30.0,
             "camera_right": 30.0, "camera_right_right": 30.0,
             "follower_left": 125.0, "follower_left_command": 125.0, "follower_right": 125.0,
             "follower_right_command": 125.0, "glide_left": 250.0, "glide_right": 250.0, "host_health": 1.0,
             "session": 0.0, "trossen_base": 30.3, "trossen_base_command": 62.5, "trossen_base_imu": 237.0}


class DryRun:
    """Fake recorder for screen tests: writes a short session log and a small dataset, moves no robot.
    Prints a rates line every second while an episode records. With camera_fault, episodes last 40 s and
    in the first one the left wrist camera stops 3 s in: its rate reads 0 and grab() failures are logged,
    as the recorder does, until the recorder's stall stop the robot config's camera_stall_timeout later,
    which fails the episode and keeps it as .mcap.failed, or until `stop` is set (the app's SIGINT). With
    stop_hangs, a session stopped that way never exits until `kill` is set (the app's SIGKILL)."""

    def __init__(self, camera_fault: bool = False, stop_hangs: bool = False) -> None:
        self.root = Path(tempfile.mkdtemp(prefix="operator_app_dry_"))
        self.usb = self.root / "usb"
        self.usb.mkdir()
        self.robot_config = self.root / "robot_config.json"
        self.robot_config.write_text(json.dumps(DRY_ROBOT))
        self.stall_s = stall_timeout(self.robot_config)
        self.running = False
        self.skip = threading.Event()
        self.camera_fault = camera_fault
        self.stop = threading.Event()
        self.stop_hangs = stop_hangs
        self.kill = threading.Event()
        self.live: dict | None = None  # the newest live haptics settings the app wrote
        ht.PROFILES = self.root / "haptic_profiles.json"
        ht.LIVE_FILE = self.root / "haptics_live.json"
        self.marks: dict[str, int] = {}  # dry-run mark presses per arm (keys m and n)

    def start(self, env: dict) -> tuple[bool, str]:
        threading.Thread(target=self._run, args=(env,), daemon=True).start()
        return True, "started (dry run)"

    def mark(self, arm: str) -> None:
        self.marks[arm] = self.marks.get(arm, 0) + 1

    def _haptics(self, f, t: float, applied: int, oscillating: set) -> tuple[int, set]:
        """Two readout lines per leader (the loop runs every 0.2 s): light noise, and every 8 s a 3 s contact
        that twists to about 1.5 N*m and grips to about 50 N. A gripper push of 14 N or more chatters."""
        live = self.live or {"seq": 0, "leaders": {}}
        if live["seq"] != applied:
            applied, oscillating = live["seq"], set()
            f.write(f"[haptics] applied seq={applied}\n")
        contact = (t % 8.0) > 5.0
        for _ in range(2):
            for arm, blocks in live["leaders"].items():
                twist = abs(random.gauss(0.08, 0.05)) + (1.5 * random.uniform(0.7, 1.0) if contact else 0.0)
                grip = abs(random.gauss(1.5, 1.0)) + (50 * random.uniform(0.7, 1.0) if contact else 0.0)
                g = blocks.get("gripper_feedback", {})
                if contact and g.get("leader_max_n", 0) >= 14 and grip > g.get("contact_on_n", 0):
                    oscillating.add(arm)
                osc = arm in oscillating
                f.write(f"[haptics] {arm} twist={twist:.3f} grip={grip:.3f} trig_vel={random.gauss(0, 0.1):.3f} "
                        f"trig_n={g.get('offset_n', 0):.3f} osc={int(osc)} marks={self.marks.get(arm, 0)}\n")
        return applied, oscillating

    def _run(self, env: dict) -> None:
        self.running = True
        parent = Path(env["PARENT"])
        practice = env.get("PRACTICE") == "1"
        name = f"{'practice_' if practice else ''}{env['PREFIX']}_{env['OPERATOR'].lower()}_{datetime.now():%Y%m%d_%H%M}"
        log = parent / "logs" / f"{name}.log"
        log.parent.mkdir(parents=True, exist_ok=True)
        ep_s, reset_s, num = 40 if self.camera_fault else 12, 20, int(env["NUM"])
        tuning = bool(env.get("HAPTICS_LIVE"))
        if tuning:
            ep_s = int(env["EP_S"])
        applied, oscillating = -1, set()

        def say(text: str) -> None:
            with log.open("a") as f:
                f.write(f"[status] {datetime.now():%Y-%m-%d %H:%M:%S} {text}\n")

        self.stop.clear()
        self.kill.clear()
        log.write_text("")
        say("staging")
        time.sleep(3)
        say(f"session episodes={num} episode_s={ep_s} reset_s={reset_s}")
        stall_s = None  # how long the camera had sent nothing when the recorder's stall stop came
        for ep in range(num):
            say(f"recording episode={ep}")
            start = time.monotonic()
            next_rates = start + 1
            fault_at = start + 3 if self.camera_fault and ep == 0 else None
            while time.monotonic() < start + ep_s and not self.stop.is_set():
                now = time.monotonic()
                dead = fault_at is not None and now >= fault_at
                with log.open("a") as f:
                    if dead:
                        f.write("[ZedPushProducer] grab() failed: CAMERA REBOOTING\n")
                    if tuning:
                        applied, oscillating = self._haptics(f, now - start, applied, oscillating)
                    if now >= next_rates:
                        next_rates += 1
                        rates = {k: (0.0 if dead and k == "camera_left" else v * random.uniform(0.98, 1.0))
                                 for k, v in DRY_RATES.items()}
                        f.write("[rates] " + " ".join(f"{k}={v:.1f}" for k, v in rates.items()) + "\n")
                    if dead and now - fault_at >= self.stall_s:
                        f.write(f"\n[session] camera 'camera_left' sent no frames for {now - fault_at:.1f} s; "
                                "stopping the session and failing the episode in progress.\n")
                        stall_s = now - fault_at
                if stall_s is not None:
                    break
                time.sleep(0.2)
            if self.stop.is_set():
                with log.open("a") as f:
                    f.write("\n\nStopping at user request (Ctrl+C).\n")
                break
            if stall_s is not None:
                break
            if ep < num - 1:
                say("reset rerecord=0")
                self.skip.clear()
                if self.skip.wait(reset_s):
                    with log.open("a") as f:
                        f.write("[session] skip reset requested by SIGUSR1\n")
                    time.sleep(2)  # the next episode opens its files
        say("stopping")
        hangs = self.stop_hangs and (stall_s is not None or self.stop.is_set())
        # The recorder renames the episode a camera stall failed to .mcap.failed once its stop finishes;
        # killed during the stop, it leaves the .mcap.
        failed = stall_s is not None and not hangs
        episode_file = parent / name / ("episode_000000.mcap" + (".failed" if failed else ""))
        if not practice:
            episode_file.parent.mkdir(parents=True)
            episode_file.write_bytes(random.randbytes(2_000_000))
        if hangs:
            with log.open("a") as f:
                f.write(f"Stopping {'failed ' if stall_s is not None else ''}episode {ep}...\n")
            self.kill.wait()
            self.running = False
            return
        if failed:
            with log.open("a") as f:
                f.write(f"Stopping failed episode {ep}...\n\n[session] episode {ep} FAILED: camera 'camera_left' sent "
                        f"no frames for {stall_s:.1f} s. Kept as {episode_file}, not part of the dataset.\n")
        time.sleep(2)
        say("exited")
        self.running = False


class OperatorApp:
    def __init__(self, dry: DryRun | None, size: tuple[int, int] | None) -> None:
        self.dry = dry
        self.size = size
        self.cfg = self.read_config()
        self.parent = Path(self.cfg["collection_folder"])
        self.operators = self.cfg["people"]

        self.root = tk.Tk()
        self.root.title("Rivet data collection (SDK recorder)")
        self.root.configure(bg=BG)
        if size:
            self.root.geometry(f"{size[0]}x{size[1]}")
            w = min(size)
        else:
            self.root.attributes("-fullscreen", True)
            w = min(self.root.winfo_screenwidth(), self.root.winfo_screenheight())
        self.root.bind("<Escape>", lambda _: self.root.destroy())
        self.root.bind_all("<ButtonPress-1>", lambda _: setattr(self, "drag_moved", False), add="+")
        self.w = w
        self.f_huge = ("DejaVu Sans", -(w // 7), "bold")
        self.f_big = ("DejaVu Sans", -(w // 11), "bold")
        self.f_title = ("DejaVu Sans", -(w // 15), "bold")
        self.f_btn = ("DejaVu Sans", -(w // 17), "bold")
        self.f_text = ("DejaVu Sans", -(w // 28))
        self.f_bold = ("DejaVu Sans", -(w // 24), "bold")
        self.f_small = ("DejaVu Sans", -(w // 34))
        self.f_small_bold = ("DejaVu Sans", -(w // 34), "bold")

        # choices made in the wizard
        self.operator: str | None = None
        self.task: dict | None = None
        self.practice = False
        self.episodes: int | None = None
        self.view_layout: str | None = None  # TV camera view for the next session; off when the app starts
        self.session_view = False  # the running session sends video to the TV
        self.haptics_on = False  # handle haptics for the next session; off when the app starts
        self.tuning: dict | None = None  # the haptics tuning session's state, while one runs (start_tune)

        self.session: Session | None = None
        self.started_mono = time.monotonic()
        self.state = "STOPPED"
        self.was_running = False
        self.last_session_practice = False
        self.copying = False
        self.starting = False
        self.sticks: list[dict] = []
        self.usb_checked = 0.0
        self.message = ("", "white")
        self.last_error = ""  # the newest traceback printed by tick(), so a repeating error prints once
        self.scroll_pos: dict[str, float] = {}  # scroll_area() position per page, until START NEW SESSION
        self.drag_moved = False  # the current press has moved more than DRAG_PX in a scroll_area()

        # camera recovery
        self.cam_busy = False  # a camera restart is running
        self.cam_message = ("", "white")
        self.cam_seen = 0  # camera failures of self.session counted so far
        self.cam_first = self.cam_last = 0.0  # monotonic times the current failures began and the newest came
        self.cam_cleared = False  # the failures stopped and camera health lines came back
        self.stop_sent: float | None = None  # monotonic time SIGINT was sent to stop this session
        self.stop_began: float | None = None  # monotonic time the app first saw this session stopping
        self.killed = False  # the app sent SIGKILL to this session's recorder
        self.recovered: Path | None = None  # session log whose camera failures were already handled

        self.footer = tk.Frame(self.root, bg=PANEL, padx=16, pady=12)
        self.footer.pack(fill="x", side="bottom")
        self.usb_label = tk.Label(self.footer, font=self.f_text, bg=PANEL, fg="white", justify="left", anchor="w",
                                  wraplength=int(w * 0.62))
        self.usb_label.pack(side="left", fill="x", expand=True)
        self.eject_btn = tk.Button(self.footer, text="EJECT USB", font=self.f_bold, relief="flat", bd=0,
                                   padx=14, pady=8, command=self.eject)
        self.eject_btn.pack(side="right")
        self.msg_label = tk.Label(self.root, font=self.f_bold, bg=BG, fg="white", wraplength=w - 40,
                                  justify="left")
        self.msg_label.pack(fill="x", side="bottom", padx=16)
        # Camera recovery messages get their own line, above the USB and start messages.
        self.cam_label = tk.Label(self.root, font=self.f_bold, bg=BG, fg="white", wraplength=w - 40,
                                  justify="left")
        self.cam_label.pack(fill="x", side="bottom", padx=16)
        self.body = tk.Frame(self.root, bg=BG)
        self.body.pack(fill="both", expand=True)

        self.page = ""
        self.anim_job = None
        if dry:  # keys m and n press the dry-run MARK buttons of the left and right Glide
            self.root.bind("<KeyPress-m>", lambda _: self.dry_mark(0))
            self.root.bind("<KeyPress-n>", lambda _: self.dry_mark(1))
        self.show("home")
        self.tick()

    # ---------- page plumbing ----------
    def show(self, page: str) -> None:
        self.page = page
        if self.anim_job is not None:
            self.root.after_cancel(self.anim_job)
            self.anim_job = None
        for child in self.body.winfo_children():
            child.destroy()
        getattr(self, f"page_{page}")()

    def title(self, text: str) -> None:
        tk.Label(self.body, text=text, font=self.f_title, bg=BG, fg="white", wraplength=self.w - 40,
                 justify="left").pack(anchor="w", padx=20, pady=(30, 16))

    def big_button(self, parent, text, color, command, fg="white", state="normal") -> tk.Button:
        return tk.Button(parent, text=text, font=self.f_btn, bg=color if state == "normal" else DISABLED, fg=fg,
                         activebackground=color, activeforeground=fg, disabledforeground="#dddddd",
                         relief="flat", bd=0, pady=18, command=command, state=state, wraplength=self.w - 80)

    def nav(self, back: str | None, next_cmd, next_text="NEXT", next_ok=True) -> None:
        row = tk.Frame(self.body, bg=BG)
        row.pack(side="bottom", fill="x", padx=20, pady=20)
        if back:
            self.big_button(row, "BACK", "#666666", lambda: self.show(back)).pack(side="left", expand=True,
                                                                                 fill="x", padx=8)
        self.big_button(row, next_text, COLORS["RECORDING"], next_cmd,
                        state="normal" if next_ok else "disabled").pack(side="left", expand=True, fill="x",
                                                                         padx=8)

    def animation(self, parts: list[str]) -> None:
        """Loop the frames of parts in a label; loads one PNG per tick, so only one frame is in memory."""
        fps, frames = anim_frames(parts)
        label = tk.Label(self.body, bg="white")
        label.pack(padx=20)
        shrink = 2 if self.w < 940 else 1  # the frames are 900 px wide

        def tick(i: int) -> None:
            img = tk.PhotoImage(file=str(frames[i]))
            if shrink > 1:
                img = img.subsample(shrink)
            label.configure(image=img)
            label.image = img
            self.anim_job = self.root.after(1000 // fps, tick, (i + 1) % len(frames))

        tick(0)

    def choice_grid(self, items: list, selected, on_pick, cols: int = 2, label=str, parent=None) -> None:
        """A grid of choice buttons in parent (the page body by default). A press that turned into a
        scroll of a scroll_area() doesn't pick."""
        grid = tk.Frame(parent or self.body, bg=BG)
        grid.pack(fill="x", padx=20)
        for i, item in enumerate(items):
            on = item == selected
            tk.Button(grid, text=label(item), font=self.f_bold, bg=BLUE if on else LIGHT,
                      fg="white" if on else "black", activebackground=BLUE if on else "#e0e0e0",
                      activeforeground="white" if on else "black", relief="flat", bd=0, pady=14,
                      wraplength=(self.w - 80) // cols,
                      command=lambda it=item: None if self.drag_moved else on_pick(it)).grid(
                row=i // cols, column=i % cols, sticky="ew", padx=6, pady=6)
        for c in range(cols):
            grid.columnconfigure(c, weight=1, uniform="choices")

    def scroll_area(self, key: str) -> tk.Frame:
        """Fill the rest of the page with an area that scrolls up and down; returns the frame to fill.

        Pack the page's fixed parts first (side="bottom" for those below), so they stay on screen.
        On the touchscreen, drag anywhere in the area to scroll it; a press that moves more than DRAG_PX
        scrolls and doesn't press the button it started on. The mouse wheel and the scrollbar on the right
        also scroll it. The scrollbar shows only when the content is taller than the area. The position
        is kept under key until START NEW SESSION, so a pick that redraws the page keeps the list where
        it was."""
        outer = tk.Frame(self.body, bg=BG)
        outer.pack(fill="both", expand=True)
        canvas = tk.Canvas(outer, bg=BG, highlightthickness=0, bd=0, yscrollincrement=40)
        bar = tk.Scrollbar(outer, orient="vertical", width=40, command=canvas.yview, troughcolor=PANEL,
                           bg=LIGHT, activebackground="white", relief="flat", bd=0)
        canvas.pack(side="left", fill="both", expand=True)
        inner = tk.Frame(canvas, bg=BG)
        item = canvas.create_window(0, 0, window=inner, anchor="nw")
        tag = f"scroll_area_{key}"
        start = {"y": 0, "restored": False}

        def on_view(first, last) -> None:
            bar.set(first, last)
            if start["restored"]:
                self.scroll_pos[key] = float(first)

        def fit(_=None) -> None:
            canvas.itemconfigure(item, width=canvas.winfo_width())
            canvas.configure(scrollregion=(0, 0, canvas.winfo_width(), inner.winfo_reqheight()))
            if inner.winfo_reqheight() > canvas.winfo_height() > 1:
                if not bar.winfo_ismapped():
                    bar.pack(side="right", fill="y", before=canvas)
            elif bar.winfo_ismapped():
                bar.pack_forget()
            # Every widget in the area gets the drag bindings, including buttons added after this call.
            todo = [inner]
            while todo:
                w = todo.pop()
                if tag not in w.bindtags():
                    w.bindtags((tag,) + w.bindtags())
                todo.extend(w.winfo_children())
            if not start["restored"] and canvas.winfo_height() > 1:
                start["restored"] = True
                canvas.yview_moveto(self.scroll_pos.get(key, 0.0))

        def press(e) -> None:
            start["y"] = e.y_root
            canvas.scan_mark(0, e.y_root)

        def motion(e) -> None:
            if abs(e.y_root - start["y"]) > DRAG_PX:
                self.drag_moved = True
            if self.drag_moved:
                canvas.scan_dragto(0, e.y_root, gain=1)

        def wheel(e) -> None:
            canvas.yview_scroll(-3 if e.num == 4 else 3, "units")

        canvas.configure(yscrollcommand=on_view)
        canvas.bind("<Configure>", fit)
        inner.bind("<Configure>", fit)
        for seq, fn in (("<ButtonPress-1>", press), ("<B1-Motion>", motion), ("<Button-4>", wheel),
                        ("<Button-5>", wheel)):
            self.root.bind_class(tag, seq, fn)
        canvas.bindtags((tag,) + canvas.bindtags())
        return inner

    # ---------- pages ----------
    def page_home(self) -> None:
        self.status_panel(self.body)
        row = tk.Frame(self.body, bg=BG)
        row.pack(fill="x", padx=20, pady=16)
        ok, why = self.can_start()
        self.start_btn = self.big_button(row, "START NEW SESSION", COLORS["RECORDING"], self.begin,
                                         state="normal" if ok else "disabled")
        self.start_btn.pack(fill="x", pady=(0, 10))
        self.why_label = tk.Label(row, text=why, font=self.f_text, bg=BG, fg="white", wraplength=self.w - 40)
        self.why_label.pack(anchor="w")
        can = self.can_restart_cameras()
        self.cam_btn = self.big_button(row, "RESTART CAMERAS", BLUE, lambda: self.restart_cameras(auto=False),
                                       state="normal" if can else "disabled")
        self.cam_btn.pack(fill="x", pady=(16, 0))
        if "haptics" in self.cfg:
            self.big_button(row, "TUNE HAPTICS", ORANGE, self.begin_tune,
                            state="normal" if ok else "disabled").pack(fill="x", pady=(16, 0))

    def page_lift(self) -> None:
        self.title("Before you start: will the lift hit anything?")
        tk.Label(self.body, text="When the session starts, the robot moves the lift to the middle BY ITSELF, "
                                 "even if nobody touches the Glides. Look at the robot now: is a table or "
                                 "anything else above or below the arms?",
                 font=self.f_text, bg=BG, fg="white", wraplength=self.w - 40, justify="left").pack(
            anchor="w", padx=20, pady=(0, 12))
        row = tk.Frame(self.body, bg=BG)  # packed before the animation so the buttons always fit
        row.pack(side="bottom", fill="x", padx=20, pady=20)
        self.big_button(row, "IT COULD HIT:\nHOW TO MOVE THE ROBOT", ORANGE, lambda: self.show("move")).pack(
            fill="x", pady=(0, 12))
        self.big_button(row, "NOTHING IN THE WAY: NEXT", COLORS["RECORDING"], lambda: self.show("who")).pack(
            fill="x")
        self.animation(LIFT_CHECK)

    def page_move(self) -> None:
        self.title("Move the robot to a safe spot")
        self.nav("lift", lambda: self.show("who"), next_text="ROBOT IS SAFE: NEXT")
        self.animation(MOVE_ROBOT)

    def page_who(self) -> None:
        self.title("1 of 4.  Who is operating?")
        self.choice_grid(self.operators, self.operator, lambda n: (setattr(self, "operator", n), self.show("who")))
        self.nav("lift", lambda: self.show("task"), next_ok=self.operator is not None)

    def page_task(self) -> None:
        self.title("2 of 4.  What are we doing?")
        # BACK and NEXT, then the practice choice, are packed at the bottom first, so they stay on screen
        # however many tasks config.yaml lists; the task list scrolls in the space between.
        self.nav("who", lambda: self.show("count"), next_ok=self.task is not None)
        mode = tk.Frame(self.body, bg=BG)
        mode.pack(side="bottom", fill="x")
        tk.Label(mode, text="Practice or real data?", font=self.f_bold, bg=BG, fg="white").pack(
            anchor="w", padx=20, pady=(20, 6))
        self.choice_grid([True, False], self.practice,
                         lambda p: (setattr(self, "practice", p), self.show("task")),
                         label=lambda p: "PRACTICE\nnot saved" if p else "REAL DATA\nsaved", parent=mode)
        self.choice_grid(self.cfg["tasks"], self.task, self.pick_task, cols=1,
                         label=lambda t: f"{t['name']}\n{fmt_min(t['episode_s'])} episodes, "
                                         f"{fmt_min(t['reset_s'])} resets", parent=self.scroll_area("task"))

    def pick_task(self, task: dict) -> None:
        if task is not self.task:
            self.episodes = task["default_episodes"]
        self.task = task
        self.show("task")

    def page_count(self) -> None:
        t = self.task
        self.title("3 of 4.  How many episodes?")
        self.choice_grid(t["episode_choices"], self.episodes,
                         lambda n: (setattr(self, "episodes", n), self.show("count")), cols=3)
        if self.episodes:
            total = self.episodes * t["episode_s"] + (self.episodes - 1) * t["reset_s"]
            text = (f"{self.episodes} x {fmt_min(t['episode_s'])} episodes,\n{fmt_min(t['reset_s'])} resets "
                    f"in between:\nabout {fmt_min(total)} in total"
                    + ("\n\nPRACTICE: nothing is saved." if self.practice else ""))
            tk.Label(self.body, text=text, font=self.f_bold, bg=BG, fg="white", justify="left").pack(
                anchor="w", padx=20, pady=30)
        self.nav("task", lambda: self.show("safety"), next_ok=self.episodes is not None)

    def page_safety(self) -> None:
        self.title("4 of 4.  Before you start")
        tk.Label(self.body, text="THE ROBOT WILL MOVE BY ITSELF:\narms go to their start pose,\nthe lift goes to the "
                                 "middle.", font=self.f_bold, bg=COLORS["STOPPED"], fg="white",
                 justify="left", padx=16, pady=12).pack(fill="x", padx=20)
        checks = ("1.  Arms and lift are clear of people,\n     the table and the bin.\n"
                  "2.  You are holding both Glides,\n     resting at neutral.\n"
                  "3.  Nothing is above or below the arms\n     (the lift moves to the middle).\n\n" + GLIDE_HELP)
        tk.Label(self.body, text=checks, font=self.f_text, bg=BG, fg="white", justify="left").pack(
            anchor="w", padx=20, pady=16)
        if "camera_view" in self.cfg:
            tk.Label(self.body, text="TV camera view", font=self.f_bold, bg=BG, fg="white").pack(
                anchor="w", padx=20)
            self.choice_grid(VIEW_CHOICES, self.view_layout,
                             lambda v: (setattr(self, "view_layout", v), self.show("safety")), cols=4,
                             label=lambda v: VIEW_LABELS[v])
        if "haptics" in self.cfg:
            tuned = self.task is not None and self.task["id"] in ht.load_profiles()
            tk.Label(self.body, text="Handle haptics (" + ("this task's tuned profile" if tuned else "defaults")
                     + ")", font=self.f_bold, bg=BG, fg="white").pack(anchor="w", padx=20)
            self.choice_grid([False, True], self.haptics_on,
                             lambda on: (setattr(self, "haptics_on", on), self.show("safety")), cols=2,
                             label=lambda on: "ON" if on else "OFF")
        summary = (f"{self.operator}  |  {self.task['name']}  |  {self.episodes} episode(s)  |  "
                   + ("PRACTICE" if self.practice else "REAL DATA") + "  |  SDK recorder"
                   + (f"  |  TV: {VIEW_LABELS[self.view_layout]}" if "camera_view" in self.cfg else "")
                   + (f"  |  BUZZ: {'ON' if self.haptics_on else 'OFF'}" if "haptics" in self.cfg else ""))
        tk.Label(self.body, text=summary, font=self.f_bold, bg=BG, fg="#9fd0ff", wraplength=self.w - 40,
                 justify="left").pack(anchor="w", padx=20)
        self.nav("count", self.start, next_text="YES, START", next_ok=self.can_start()[0])

    def page_live(self) -> None:
        self.status_panel(self.body)
        self.live_box = tk.Frame(self.body, bg=BG)
        self.live_box.pack(fill="x", padx=20, pady=12)
        self.live_state = None
        # Packed under live_box while an episode records (see refresh_rates).
        self.rates_box = tk.Frame(self.body, bg=PANEL, padx=12, pady=8)
        self.rate_names: list[str] = []  # the streams in rates_box now, in order
        self.rate_values: list[tk.Label] = []
        self.rates_shown = False
        if self.session_view:
            self.view_row()

    def refresh_live_box(self) -> None:
        if self.state == self.live_state:
            return
        self.live_state = self.state
        for child in self.live_box.winfo_children():
            child.destroy()
        if self.state == "RESET":
            tk.Label(self.live_box, text="Reset done? Stop the base\nand let go of the joystick,\nthen press SKIP RESET.",
                     font=self.f_title, bg=BG, fg=COLORS["RESET"], justify="center",
                     wraplength=self.w - 60).pack(fill="x", pady=(0, 10))
            self.big_button(self.live_box, "SKIP RESET  >  START NEXT EPISODE", BLUE, self.skip_reset).pack(
                fill="x")
            tk.Label(self.live_box, text="(or press RIGHT on the left Glide)", font=self.f_text, bg=BG,
                     fg="white", wraplength=self.w - 60).pack(pady=(6, 0))
        elif self.state == "NEXT":
            tk.Label(self.live_box, text="Saving the last episode.\nKeep the base still and\nthe Glides at "
                                         "neutral:\nthe next episode starts\nin a few seconds.",
                     font=self.f_title, bg=BG, fg="#9fd0ff", justify="center",
                     wraplength=self.w - 60).pack(fill="x")
        elif self.state == "RECORDING":
            # Two lines, so the problems box and the rates box under it still fit on the screen.
            tk.Label(self.live_box, text="Left Glide: RIGHT = end the episode early,\nLEFT = redo it, "
                                         "hold TOP = stop the session.",
                     font=self.f_text, bg=BG, fg="white", justify="left", wraplength=self.w - 60).pack(anchor="w")

    def refresh_rates(self) -> None:
        """While an episode records, show each stream's records per second in two columns (see rate_text);
        hide the box otherwise, and for recorders that print no rates lines."""
        rows = self.session.rate_rows() if self.session is not None and self.state == "RECORDING" else []
        if not rows:
            if self.rates_shown:
                self.rates_box.pack_forget()
                self.rates_shown = False
            return
        names = [name for name, _, _ in rows]
        if names != self.rate_names:
            for child in self.rates_box.winfo_children():
                child.destroy()
            tk.Label(self.rates_box, text="Records per second", font=self.f_small, bg=PANEL,
                     fg=GRAY_TEXT).grid(row=0, column=0, columnspan=4, sticky="w")
            half = (len(rows) + 1) // 2
            self.rate_values = []
            for i, name in enumerate(names):
                row, col = 1 + i % half, 2 * (i // half)
                tk.Label(self.rates_box, text=name, font=self.f_small, bg=PANEL, fg="white", anchor="w").grid(
                    row=row, column=col, sticky="w")
                value = tk.Label(self.rates_box, font=self.f_small_bold, bg=PANEL, anchor="e", width=4)
                value.grid(row=row, column=col + 1, sticky="e", padx=(4, 12 if col == 0 else 0))
                self.rate_values.append(value)
            self.rates_box.columnconfigure(0, weight=1)
            self.rates_box.columnconfigure(2, weight=1)
            self.rate_names = names
        for value, (_, rate, want) in zip(self.rate_values, rows):
            text, color = rate_text(rate, want)
            value.configure(text=text, fg=color)
        if not self.rates_shown:
            self.rates_box.pack(after=self.live_box, fill="x", padx=20, pady=(0, 12))
            self.rates_shown = True

    def status_panel(self, parent) -> None:
        self.panel = tk.Frame(parent)
        self.panel.pack(fill="both", expand=True)
        self.p_big = tk.Label(self.panel, font=self.f_huge)
        self.p_mid = tk.Label(self.panel, font=self.f_big)
        self.p_small = tk.Label(self.panel, font=self.f_text)
        for label in (self.p_big, self.p_mid, self.p_small):
            label.pack(expand=True)
        # Shown under the panel only while the session on screen has problems (see refresh_problems).
        self.p_err = tk.Label(parent, font=self.f_bold, bg="#5a0f17", fg="white", justify="left", anchor="w",
                              wraplength=self.w - 60, padx=14, pady=10)

    def refresh_problems(self) -> None:
        """Show the newest problems of the session on screen, or hide the box when it has none."""
        problems = self.session.problems[-MAX_PROBLEMS:] if self.session else []
        if not problems:
            self.p_err.pack_forget()
            return
        text = "PROBLEM - write it on the error log sheet:\n" + "\n".join(problems)
        if self.p_err.cget("text") != text:
            self.p_err.configure(text=text)
        if not self.p_err.winfo_ismapped():
            self.p_err.pack(after=self.panel, fill="x", padx=20, pady=(10, 0))

    # ---------- actions ----------
    def view_row(self) -> None:
        """LIVE page buttons that switch the TV layout while the session sends video to it."""
        row = tk.Frame(self.body, bg=BG)
        row.pack(side="bottom", fill="x", padx=20, pady=(0, 12))
        tk.Label(row, text="TV:", font=self.f_bold, bg=BG, fg="white").pack(side="left", padx=(0, 8))
        for layout in VIEW_CHOICES[1:]:
            on = layout == self.view_layout
            # The touch pointer stays on the last tapped button, so its hover colors must show the choice too.
            tk.Button(row, text=VIEW_LABELS[layout], font=self.f_bold, bg=BLUE if on else LIGHT,
                      fg="white" if on else "black", activebackground=BLUE if on else "#e0e0e0",
                      activeforeground="white" if on else "black", relief="flat", bd=0, pady=10,
                      command=lambda v=layout: self.pick_view_layout(v)).pack(side="left", expand=True,
                                                                              fill="x", padx=4)

    def pick_view_layout(self, layout: str) -> None:
        self.view_layout = layout
        self.send_view_layout()
        self.show("live")

    def send_view_layout(self) -> None:
        """Tell the TV computer which layout to show. A TV that does not answer is reported; the
        recording does not depend on it."""
        view, layout = self.cfg.get("camera_view"), self.view_layout
        if not view or not layout or self.dry:
            return
        url = f"http://{view['receiver']}:{view['receiver_port']}/layout?name={layout}"

        def run() -> None:
            try:
                urllib.request.urlopen(urllib.request.Request(url, method="POST"), timeout=3).close()
            except OSError as e:
                text = f"TV {view['receiver']} did not answer ({e}). The recording is not affected."
                self.root.after(0, lambda: setattr(self, "message", (text, "#ffd24d")))

        threading.Thread(target=run, daemon=True).start()

    def session_robot_config(self, view: bool, leaders: dict | None) -> str:
        """Write the robot config with this session's video_forward block (view) and each haptics leader's
        blocks (leaders: {arm: {"haptics": ..., "gripper_feedback": ...}}) added; returns its path."""
        cfg = json.loads(Path(self.cfg["robot_config"]).read_text())
        if view:
            v = self.cfg["camera_view"]
            cfg["backend"]["video_forward"] = {"port": v["forward_port"], "streams": v["streams"]}
        if leaders:
            arms = cfg["hardware"]["arms"]
            for leader, blocks in leaders.items():
                if leader not in arms:
                    raise ValueError(f"haptics leader {leader!r} is not an arm in the robot config "
                                     f"({', '.join(arms)}); fix haptics.leaders in config.yaml")
                arms[leader].update(blocks)
        ht.write_atomic(SESSION_ROBOT_CONFIG, cfg)
        return str(SESSION_ROBOT_CONFIG)

    def read_config(self) -> dict:
        cfg = load_config()
        if self.dry:
            cfg["collection_folder"] = str(self.dry.root / "collection")
            cfg["practice_folder"] = str(self.dry.root / "practice")
        return cfg

    def begin(self) -> None:
        try:
            self.cfg = self.read_config()
        except ValueError as e:
            self.message = (f"Setup file problem, call support:\n{e}", "#ff8080")
            self.show("home")
            return
        self.parent = Path(self.cfg["collection_folder"])
        self.operators = self.cfg["people"]
        self.message = ("", "white")
        self.scroll_pos.clear()
        self.show("lift")

    def running(self) -> bool:
        return self.dry.running if self.dry else recorder_running()

    def can_start(self) -> tuple[bool, str]:
        if self.starting:
            return False, "Starting..."
        if self.running():
            return False, "A session is running."
        if self.copying:
            return False, "Wait: saving the last session to the USB stick."
        if self.cam_busy:
            return False, "Wait: restarting the cameras."
        return True, "Ready (SDK recorder)."

    def start(self) -> None:
        # The SAFETY page's button reflects can_start() when the page was drawn; a camera restart can
        # begin after that, and a session started during it would find no cameras.
        ok, why = self.can_start()
        if not ok:
            self.message = (why, "#ffd24d")
            self.show("home")
            return
        t = self.task
        robot_config = self.cfg["robot_config"]
        self.session_view = bool(self.view_layout) and "camera_view" in self.cfg
        haptics = self.haptics_on and "haptics" in self.cfg
        if (self.session_view or haptics) and not self.dry:
            try:
                leaders = (ht.task_blocks(t["id"], self.cfg["haptics"]["leaders"], tuning=False)
                           if haptics else None)
                robot_config = self.session_robot_config(view=self.session_view, leaders=leaders)
            except (OSError, ValueError, KeyError, TypeError) as e:
                self.message = (f"Could not set up the TV view or haptics, call support:\n{e}", "#ff8080")
                self.show("home")
                return
        env = dict(os.environ, NUM=str(self.episodes), EP_S=str(t["episode_s"]), RESET_S=str(t["reset_s"]),
                   TASK=t["text"], PREFIX=f"rivet_{t['id']}", OPERATOR=self.operator or "",
                   PRACTICE="1" if self.practice else "0", PARENT=self.cfg["collection_folder"],
                   PRACTICE_DIR=self.cfg["practice_folder"], RECORDER=self.cfg["recorder"],
                   ROBOT_CONFIG=robot_config)
        if self.session_view:
            self.send_view_layout()
        self.starting = True
        self.last_session_practice = self.practice
        self.message = ("", "white")
        self.cam_message = ("", "white")
        self.show("live")
        self.launch(env)

    def launch(self, env: dict) -> None:
        """Run start_session.sh with env (or the dry run) and report through after_start()."""
        if self.dry:
            self.after_start(*self.dry.start(env))
            return

        def run() -> None:
            r = subprocess.run(["bash", str(HERE / "start_session.sh")], capture_output=True, text=True, env=env)
            self.root.after(0, self.after_start, r.returncode == 0, (r.stdout + r.stderr).strip())

        threading.Thread(target=run, daemon=True).start()

    def after_start(self, ok: bool, out: str) -> None:
        if not ok:
            self.message = (f"Could not start. Call support.\n{out.splitlines()[-1] if out else ''}", "#ff8080")
            self.starting = False
            self.show("home")
            return
        self.root.after(15000, lambda: setattr(self, "starting", False))

    def skip_reset(self) -> None:
        if self.session is not None and self.session.state == "RESET":
            self.session.state, self.session.since = "NEXT", datetime.now()  # instant feedback
        if self.dry:
            self.dry.skip.set()
            return
        for pid in recorder_pids():
            try:
                os.kill(pid, signal.SIGUSR1)
            except ProcessLookupError:
                pass  # the recorder exited between the lookup and the signal

    # ---------- haptics tuning ----------
    def begin_tune(self) -> None:
        try:
            self.cfg = self.read_config()
        except ValueError as e:
            self.message = (f"Setup file problem, call support:\n{e}", "#ff8080")
            self.show("home")
            return
        self.parent = Path(self.cfg["collection_folder"])
        self.message = ("", "white")
        self.scroll_pos.clear()
        self.show("tune_task")

    def page_tune_task(self) -> None:
        self.title("Tune haptics: which task?")
        self.nav("home", lambda: self.show("tune_safety"), next_ok=self.task is not None)
        profiles = ht.load_profiles()
        self.choice_grid(self.cfg["tasks"], self.task, lambda t: (setattr(self, "task", t), self.show("tune_task")),
                         cols=1, label=lambda t: f"{t['name']}\n" + ("tuned" if t["id"] in profiles else "not tuned yet"),
                         parent=self.scroll_area("tune_task"))

    def mark_help(self) -> str:
        names = {a: ("LEFT" if "left" in a else "RIGHT" if "right" in a else a) for a in self.cfg["haptics"]["leaders"]}
        marks = self.cfg["haptics"]["marks"]
        if not marks:
            return "No MARK buttons in config.yaml (haptics.marks): MARK is off."
        return "MARK buttons: " + ", ".join(f"{names[a]} Glide {GLIDE_BUTTON_NAMES[b]}" for a, b in marks.items())

    def page_tune_safety(self) -> None:
        self.title(f"Tune: {self.task['name']}")
        tk.Label(self.body, text="THE ROBOT WILL MOVE BY ITSELF:\narms go to their start pose,\nthe lift goes to the "
                                 "middle.", font=self.f_bold, bg=COLORS["STOPPED"], fg="white",
                 justify="left", padx=16, pady=12).pack(fill="x", padx=20)
        text = ("1.  Arms and lift are clear of people.\n"
                "2.  You hold both Glides, resting at neutral.\n"
                "3.  The task's objects are in reach.\n\n"
                "This is a PRACTICE session: nothing is saved except the haptics you SAVE FOR TASK. "
                "The gripper push moves the trigger, and with it the robot's gripper.\n\n" + self.mark_help())
        tk.Label(self.body, text=text, font=self.f_text, bg=BG, fg="white", justify="left",
                 wraplength=self.w - 40).pack(anchor="w", padx=20, pady=16)
        self.nav("tune_task", self.start_tune, next_text="YES, START", next_ok=self.can_start()[0])

    def start_tune(self) -> None:
        ok, why = self.can_start()
        if not ok:
            self.message = (why, "#ffd24d")
            self.show("home")
            return
        t = self.task
        arms = self.cfg["haptics"]["leaders"]
        self.tuning = {"task": t, "arms": arms, "blocks": ht.task_blocks(t["id"], arms, tuning=True),
                       "arm": arms[0], "channel": "twist", "seq": 0, "step": "", "data": {}, "note": "",
                       "cap": {}, "marks_seen": 0, "live": False}
        try:
            self.write_live()
            robot_config = self.cfg["robot_config"] if self.dry else \
                self.session_robot_config(view=False, leaders=self.tuning["blocks"])
        except (OSError, ValueError, KeyError, TypeError) as e:
            self.tuning = None
            self.message = (f"Could not set up haptics tuning, call support:\n{e}", "#ff8080")
            self.show("home")
            return
        env = dict(os.environ, NUM="1", EP_S=str(TUNE_EPISODE_S), RESET_S="0", TASK=t["text"],
                   PREFIX=f"rivet_{t['id']}", OPERATOR="tuning", PRACTICE="1", PARENT=self.cfg["collection_folder"],
                   PRACTICE_DIR=self.cfg["practice_folder"], RECORDER=self.cfg["recorder"], ROBOT_CONFIG=robot_config,
                   HAPTICS_LIVE=str(ht.LIVE_FILE),
                   HAPTICS_MARKS=",".join(f"{a}:{b}" for a, b in self.cfg["haptics"]["marks"].items()))
        self.starting = True
        self.last_session_practice = True
        self.session_view = False
        self.message = ("", "white")
        self.cam_message = ("", "white")
        self.show("tune")
        self.launch(env)

    def dry_mark(self, index: int) -> None:
        if self.dry and self.tuning and index < len(self.tuning["arms"]):
            self.dry.mark(self.tuning["arms"][index])

    def write_live(self) -> None:
        """Send the current values to the recorder: the buzz is silenced while the gripper is tuned, so
        its pulses don't read as trigger chatter."""
        tn = self.tuning
        tn["seq"] += 1
        payload = ht.live_payload(tn["seq"], tn["blocks"], set(tn["arms"]) if tn["channel"] == "grip" else set())
        ht.write_atomic(ht.LIVE_FILE, payload)
        if self.dry:
            self.dry.live = payload

    def tune_set(self, **changes) -> None:
        tn = self.tuning
        if changes.get("channel", tn["channel"]) != tn["channel"] or changes.get("arm", tn["arm"]) != tn["arm"]:
            tn["step"], tn["data"], tn["note"] = "", {}, ""
        tn.update(changes)
        if "channel" in changes:
            self.write_live()
        self.show("tune")

    def tune_values(self) -> dict:
        tn = self.tuning
        blocks = tn["blocks"][tn["arm"]]
        return blocks["haptics"] if tn["channel"] == "twist" else blocks["gripper_feedback"]

    def grip_on(self) -> bool:
        g = self.tuning["blocks"][self.tuning["arm"]]["gripper_feedback"]
        return g["leader_max_n"] > 0 or g["offset_n"] > 0

    def strength_cap(self) -> float:
        tn = self.tuning
        g = tn["blocks"][tn["arm"]]["gripper_feedback"]
        return min(tn["cap"].get(tn["arm"], ht.MAX_TRIGGER_N), ht.MAX_TRIGGER_N - g["offset_n"])

    def tune_adjust(self, what: str, step: float) -> None:
        """One +/- press on the selected arm and channel, kept inside what the recorder accepts."""
        v = self.tune_values()
        if what == "start" and self.tuning["channel"] == "twist":
            v["twist_deadband_nm"] = round(min(max(0.0, v["twist_deadband_nm"] + step), v["twist_max_nm"] - 0.05), 3)
        elif what == "full" and self.tuning["channel"] == "twist":
            v["twist_max_nm"] = round(max(v["twist_max_nm"] + step, v["twist_deadband_nm"] + 0.05), 3)
        elif what == "start":
            v["contact_on_n"] = round(min(max(0.0, v["contact_on_n"] + step), v["follower_max_n"] - 1.0), 1)
            v["contact_off_n"] = min(v["contact_off_n"], v["contact_on_n"])
        elif what == "full":
            v["follower_max_n"] = round(max(v["follower_max_n"] + step, v["contact_on_n"] + 1.0), 1)
        elif what == "strength":
            v["leader_max_n"] = round(min(max(0.0, v["leader_max_n"] + step), self.strength_cap()), 1)
        elif what == "damping":
            v["damping_n_s_per_rad"] = round(max(0.0, v["damping_n_s_per_rad"] + step), 2)
        self.write_live()
        self.show("tune")

    def toggle_grip(self) -> None:
        tn = self.tuning
        g = tn["blocks"][tn["arm"]]["gripper_feedback"]
        if self.grip_on():
            g.update(leader_max_n=0.0, offset_n=0.0)
        else:
            tuned = {k: g[k] for k in ("contact_on_n", "contact_off_n", "follower_max_n")}
            g.update(ht.GRIP_START, **tuned)
            g["leader_max_n"] = min(g["leader_max_n"], self.strength_cap())
        self.write_live()
        self.show("tune")

    def tune_step(self, step: str) -> None:
        """Start QUIET, MARK or FIND LIMIT on the selected arm and channel."""
        tn = self.tuning
        s = self.session
        tn["step"], tn["note"] = step, ""
        tn["data"] = {"t0": time.monotonic(),
                      "total0": s.haptics_total.get(tn["arm"], 0) if s else 0,
                      "marks0": len(s.haptic_marks) if s else 0}
        if step == "limit":
            g = tn["blocks"][tn["arm"]]["gripper_feedback"]
            tn["data"]["restore"] = g["leader_max_n"]
            tn["cap"].pop(tn["arm"], None)
            g["leader_max_n"] = min(5.0, ht.MAX_TRIGGER_N - g["offset_n"])
            self.write_live()
            tn["data"].update(next_s=time.monotonic() + 1.0, seq=tn["seq"],
                              total_at_post=tn["data"]["total0"])
        self.show("tune")

    def save_tune(self) -> None:
        tn = self.tuning
        leaders = {}
        for arm, blocks in tn["blocks"].items():
            g = blocks["gripper_feedback"]
            leaders[arm] = {"haptics": blocks["haptics"]}
            if g["leader_max_n"] > 0 or g["offset_n"] > 0:
                leaders[arm]["gripper_feedback"] = g
        try:
            ht.save_profile(tn["task"]["id"], leaders)
            tn["note"] = f"Saved for {tn['task']['name']}. Real sessions of this task use it when haptics is ON."
        except OSError as e:
            tn["note"] = f"Could not save: {e}"
        self.show("tune")

    def stop_tune(self) -> None:
        if self.dry:
            self.dry.stop.set()
            return
        for pid in recorder_pids():
            try:
                os.kill(pid, signal.SIGINT)
            except ProcessLookupError:
                pass  # the recorder exited between the lookup and the signal

    def tune_buttons(self, items: list) -> None:
        """A row of small buttons: (text, command, enabled)."""
        row = tk.Frame(self.body, bg=BG)
        row.pack(fill="x", padx=16, pady=3)
        for text, cmd, ok in items:
            tk.Button(row, text=text, font=self.f_small_bold, bg=BLUE if ok else DISABLED, fg="white",
                      activebackground=BLUE, activeforeground="white", disabledforeground="#dddddd", relief="flat",
                      bd=0, pady=12, command=cmd, state="normal" if ok else "disabled").pack(
                side="left", expand=True, fill="x", padx=4)

    def page_tune(self) -> None:
        tn = self.tuning
        if tn is None:
            self.show("home")
            return
        tk.Label(self.body, text=f"Tune: {tn['task']['name']}", font=self.f_bold, bg=BG, fg="white",
                 wraplength=self.w - 40, justify="left").pack(anchor="w", padx=20, pady=(16, 6))
        bottom = tk.Frame(self.body, bg=BG)
        bottom.pack(side="bottom", fill="x", padx=20, pady=12)
        self.big_button(bottom, "SAVE FOR TASK", COLORS["RECORDING"], self.save_tune).pack(
            side="left", expand=True, fill="x", padx=(0, 6))
        self.big_button(bottom, "STOP", COLORS["STOPPED"], self.stop_tune).pack(side="left", expand=True, fill="x")
        names = {a: ("LEFT" if "left" in a else "RIGHT" if "right" in a else a) for a in tn["arms"]}
        self.choice_grid(tn["arms"], tn["arm"], lambda a: self.tune_set(arm=a), cols=len(tn["arms"]),
                         label=lambda a: names[a])
        self.choice_grid(["twist", "grip"], tn["channel"], lambda c: self.tune_set(channel=c), cols=2,
                         label=lambda c: "WRIST BUZZ" if c == "twist" else "GRIPPER PUSH")
        self.tune_canvas = tk.Canvas(self.body, bg="#1b1b1b", height=int(self.w * 0.38), highlightthickness=0)
        self.tune_canvas.pack(fill="x", padx=20, pady=(10, 4))
        self.tune_label = tk.Label(self.body, font=self.f_small, bg=BG, fg="white", justify="left", anchor="w",
                                   wraplength=self.w - 40)
        self.tune_label.pack(fill="x", padx=20, pady=(0, 6))
        live = tn["live"]
        idle = live and not tn["step"]
        twist = tn["channel"] == "twist"
        unit = "N*m" if twist else "N"
        small, big = (0.05, 0.1) if twist else (1.0, 5.0)
        self.tune_buttons([("QUIET 10 s", lambda: self.tune_step("quiet"), idle),
                           ("MARK START + HARDEST", lambda: self.tune_step("mark"),
                            idle and bool(self.cfg["haptics"]["marks"].get(tn["arm"]) is not None)),
                           ("CANCEL", lambda: self.tune_cancel(), bool(tn["step"]))])
        self.tune_buttons([(f"START -{small:g}", lambda: self.tune_adjust("start", -small), idle),
                           (f"START +{small:g}", lambda: self.tune_adjust("start", small), idle),
                           (f"FULL -{big:g}", lambda: self.tune_adjust("full", -big), idle),
                           (f"FULL +{big:g}", lambda: self.tune_adjust("full", big), idle)])
        if not twist:
            on = self.grip_on()
            self.tune_buttons([("PUSH OFF" if on else "PUSH ON", self.toggle_grip, idle),
                               ("STRENGTH -1", lambda: self.tune_adjust("strength", -1.0), idle and on),
                               ("STRENGTH +1", lambda: self.tune_adjust("strength", 1.0), idle and on),
                               ("FIND LIMIT", lambda: self.tune_step("limit"), idle and on)])
            self.tune_buttons([("DAMPING -0.5", lambda: self.tune_adjust("damping", -0.5), idle and on),
                               ("DAMPING +0.5", lambda: self.tune_adjust("damping", 0.5), idle and on)])
        tn["unit"] = unit
        self.refresh_tune(self.running())

    def tune_cancel(self) -> None:
        tn = self.tuning
        if tn["step"] == "limit":
            g = tn["blocks"][tn["arm"]]["gripper_feedback"]
            g["leader_max_n"] = min(tn["data"].get("restore", 0.0), self.strength_cap())
            self.write_live()
        tn["step"], tn["data"], tn["note"] = "", {}, "Cancelled."
        self.show("tune")

    def refresh_tune(self, running: bool) -> None:
        tn = self.tuning
        if tn is None or not hasattr(self, "tune_label") or not self.tune_label.winfo_exists():
            return
        s = self.session
        lines = s.haptics.get(tn["arm"], []) if s is not None else []
        fresh = s is not None and time.monotonic() - s.haptics_mono < 1.0
        live = running and fresh
        if live != tn["live"]:
            tn["live"] = live
            self.show("tune")
            return
        key = "twist" if tn["channel"] == "twist" else "grip"
        self.run_tune_step(s, lines, key, fresh)
        v = self.tune_values()
        if tn["channel"] == "twist":
            start, full = v["twist_deadband_nm"], v["twist_max_nm"]
            values = (f"Buzz starts at {start:.2f} N*m, strongest at {full:.2f} N*m")
        else:
            start, full = v["contact_on_n"], v["follower_max_n"]
            cap = tn["cap"].get(tn["arm"])
            values = (f"Push {'ON' if self.grip_on() else 'OFF'}: starts at {start:.1f} N grip, hardest at "
                      f"{full:.1f} N\nstrength {v['leader_max_n']:.0f} N" + (f" (limit {cap:.0f})" if cap else "")
                      + f", damping {v['damping_n_s_per_rad']:.1f}, holds open with {v['offset_n']:.0f} N")
        now = lines[-1] if lines else {}
        osc = now.get("osc", 0.0) >= 1.0 and tn["channel"] == "grip"
        sent = s is not None and s.haptics_applied >= tn["seq"]
        state = (describe(s, running)[1] if not live else
                 f"now {now.get(key, 0.0):.2f} {tn.get('unit', '')}" + ("   CHATTER: push stopped" if osc else ""))
        status = "" if not live else ("settings live" if sent else "sending settings...")
        err = f"\nRecorder refused the settings: {s.haptics_error}" if s is not None and s.haptics_error else ""
        self.tune_label.configure(
            text=f"{values}\n{state}   {status}{err}\n{self.tune_instruction()}{tn['note']}",
            fg="#ff8080" if osc or err else "white")
        self.draw_tune(lines[-100:], key, start, full)

    def tune_instruction(self) -> str:
        tn = self.tuning
        arm = "LEFT" if "left" in tn["arm"] else "RIGHT"
        if tn["step"] == "quiet":
            left = max(0, ht.QUIET_S - int(time.monotonic() - tn["data"]["t0"]))
            what = ("move the arm freely, slow and fast, twisting the wrist" if tn["channel"] == "twist" else
                    "open and close the trigger in the air, slow and fast")
            return f"QUIET ({arm}): {what}. Touch nothing. {left} s\n"
        if tn["step"] == "mark":
            bit = self.cfg["haptics"]["marks"][tn["arm"]]
            which = "START (where you want to feel it begin)" if "start" not in tn["data"] else \
                "HARDEST (where it should be strongest)"
            return f"MARK ({arm}): do the task, press the {GLIDE_BUTTON_NAMES[bit]} button at {which}\n"
        if tn["step"] == "limit":
            g = tn["blocks"][tn["arm"]]["gripper_feedback"]
            return (f"FIND LIMIT ({arm}): hold the object and squeeze and release. Strength "
                    f"{g['leader_max_n']:.0f} N, rising each second until it chatters\n")
        return ""

    def run_tune_step(self, s, lines: list, key: str, fresh: bool) -> None:
        """Advance QUIET, MARK or FIND LIMIT from the readout lines."""
        tn = self.tuning
        step, d = tn["step"], tn["data"]
        if not step or s is None:
            return
        arm = tn["arm"]
        blocks = tn["blocks"][arm]
        if step == "quiet" and time.monotonic() - d["t0"] >= ht.QUIET_S:
            new = s.haptics_total.get(arm, 0) - d["total0"]
            samples = [line.get(key, 0.0) for line in lines[-new:]] if new > 0 else []
            if len(samples) < ht.QUIET_S * 5:
                tn["note"] = "QUIET got too few readings; try again."
            else:
                tn["note"] = "QUIET: " + ht.apply_quiet(tn["channel"], blocks, samples)
                self.write_live()
            tn["step"], tn["data"] = "", {}
            self.show("tune")
        elif step == "mark":
            for m_arm, _, twist, grip in s.haptic_marks[d["marks0"]:]:
                d["marks0"] += 1
                if m_arm != arm:
                    continue
                value = twist if key == "twist" else grip
                if "start" not in d:
                    d["start"] = value
                    tn["note"] = f"START marked at {value:.2f}."
                else:
                    tn["note"] = "MARK: " + ht.apply_marks(tn["channel"], blocks, d["start"], value)
                    tn["step"], tn["data"] = "", {}
                    self.write_live()
                    self.show("tune")
                    return
        elif step == "limit":
            g = blocks["gripper_feedback"]
            if not fresh:
                g["leader_max_n"] = min(d["restore"], self.strength_cap())
                tn["note"] = "FIND LIMIT stopped: no readings from the recorder."
                tn["step"], tn["data"] = "", {}
                self.write_live()
                self.show("tune")
                return
            since = s.haptics_total.get(arm, 0) - d["total_at_post"]
            applied = s.haptics_applied >= d["seq"]
            chatter = applied and since > 0 and any(line.get("osc", 0.0) >= 1.0 for line in lines[-since:])
            top = ht.MAX_TRIGGER_N - g["offset_n"]
            if chatter or (time.monotonic() >= d["next_s"] and g["leader_max_n"] >= top):
                cap = round(g["leader_max_n"] / 2.0, 1) if chatter else top
                tn["cap"][arm] = cap
                g["leader_max_n"] = min(d["restore"] or cap, cap)
                tn["note"] = (f"Chattered at {g['leader_max_n'] if not chatter else cap * 2:.0f} N: limit set to {cap:.0f} N."
                              if chatter else f"No chatter up to {top:.0f} N: no limit below the maximum.")
                tn["step"], tn["data"] = "", {}
                self.write_live()
                self.show("tune")
            elif time.monotonic() >= d["next_s"] and applied:
                g["leader_max_n"] = min(g["leader_max_n"] + 1.0, top)
                self.write_live()
                d.update(next_s=time.monotonic() + 1.0, seq=tn["seq"], total_at_post=s.haptics_total.get(arm, 0))

    def draw_tune(self, lines: list, key: str, start: float, full: float) -> None:
        c = self.tune_canvas
        c.delete("all")
        w, h = max(c.winfo_width(), 10), int(c.cget("height"))
        values = [line.get(key, 0.0) for line in lines]
        top = max([full * 1.25] + values) or 1.0
        y = lambda v: h - 8 - (h - 16) * min(v, top) / top
        for value, color, text in ((start, "#7dff9a", "start"), (full, "#e07000", "hardest")):
            c.create_line(0, y(value), w, y(value), fill=color, dash=(6, 4))
            c.create_text(w - 6, y(value) - 4, text=f"{text} {value:.2f}", fill=color, anchor="se", font=self.f_small)
        if len(values) > 1:
            step = w / 99
            c.create_line(*[p for i, v in enumerate(values) for p in (i * step, y(v))], fill="white", width=2)
        c.create_text(6, 6, text="last 10 s", fill=GRAY_TEXT, anchor="nw", font=self.f_small)

    # ---------- cameras ----------
    def camera_names(self, serials: list[str]) -> str:
        names = {} if self.dry else robot_names(Path(self.cfg["robot_config"]))[0]
        return ", ".join(f"{names.get(s, 'camera')} ({s})" for s in serials)

    def can_restart_cameras(self) -> bool:
        return not (self.cam_busy or self.starting or self.running())

    def restart_cameras(self, auto: bool) -> None:
        """Restart the camera service in the background, then check that every camera is listed again."""
        if not self.can_restart_cameras():
            return
        self.cam_busy = True
        first = "The cameras failed, so they are being restarted." if auto else "Restarting the cameras."
        self.cam_message = (f"{first} Wait about 30 seconds.", "#ffd24d")
        serials = [] if self.dry else sorted(robot_names(Path(self.cfg["robot_config"]))[0])

        def run() -> None:
            missing, error = [], ""
            if self.dry:
                time.sleep(3)
            else:
                try:
                    missing = restart_camera_service(serials)
                except RuntimeError as e:
                    missing, error = serials, str(e)
            self.root.after(0, self.after_camera_restart, missing, error)

        threading.Thread(target=run, daemon=True).start()

    def after_camera_restart(self, missing: list[str], error: str) -> None:
        self.cam_busy = False
        if error:
            self.cam_message = (f"Could not restart the cameras. Power cycle the Rivet.\n{error[-150:]}", "#ff8080")
        elif missing:
            cable = "its cable" if len(missing) == 1 else "their cables"
            self.cam_message = (f"Cameras restarted, but {self.camera_names(missing)} not found. "
                                f"Check {cable}, then power cycle the Rivet.", "#ff8080")
        else:
            self.cam_message = ("Cameras restarted and all found. You can start a new session.", "#7dff9a")

    def stop_recorder(self) -> None:
        """Send SIGINT, which makes the recorder save the episode and end the session, as Ctrl+C does."""
        self.stop_sent = time.monotonic()
        self.cam_message = ("The cameras stopped. Stopping the session to restart them...", "#ffd24d")
        if self.dry:
            self.dry.stop.set()
            return
        for pid in recorder_pids():
            try:
                os.kill(pid, signal.SIGINT)
            except ProcessLookupError:
                pass  # the recorder exited between the lookup and the signal

    def kill_recorder(self) -> None:
        """SIGKILL a recorder that cannot finish stopping, and add a line to the session log saying its last
        episode's MCAP needs `mcap recover` (status_display.py shows that line as a problem)."""
        self.killed = True
        if self.dry:
            self.dry.kill.set()
        else:
            for pid in recorder_pids():
                try:
                    os.kill(pid, signal.SIGKILL)
                except ProcessLookupError:
                    pass  # the recorder exited between the lookup and the signal
        with self.session.path.open("a") as f:
            f.write(f"\n[operator_app] {datetime.now():%Y-%m-%d %H:%M:%S} recorder killed: still stopping "
                    f"{KILL_AFTER_S} s after the stop began, with failed cameras; the last episode's MCAP has "
                    "no footer and needs mcap recover\n")
        self.cam_message = ("The session could not finish stopping because of the cameras, so the app "
                            "ended it.", "#ff8080")

    def watch_cameras(self, running: bool) -> None:
        """Stop a running session whose camera failures have not cleared after CAMERA_STOP_AFTER_S, kill it
        if it is still stopping KILL_AFTER_S after the stop began, and restart the cameras once a session
        with camera failures has ended."""
        s = self.session
        if s is None or s.camera_failures == 0:
            return
        now = time.monotonic()
        if s.camera_failures > self.cam_seen:
            if self.cam_seen == 0 or self.cam_cleared:
                self.cam_first = now
            self.cam_seen, self.cam_last, self.cam_cleared = s.camera_failures, now, False
        if running:
            # The stop is under way once the app has sent SIGINT, or once the log says the recorder is
            # stopping (the operator's stop, or the recorder's own camera stall stop).
            if self.stop_sent is not None or s.state == "STOPPED":
                if self.stop_began is None:
                    self.stop_began = now
                if self.killed or self.cam_cleared:
                    return
                if now - self.stop_began >= KILL_AFTER_S:
                    self.kill_recorder()
                else:
                    left = int(KILL_AFTER_S - (now - self.stop_began)) + 1
                    self.cam_message = (f"The cameras stopped, so the session is stopping. If it has not "
                                        f"stopped in {left} s, the app ends it.", "#ffd24d")
                return
            # Failures clear when they stop coming and frames come back; a camera stack that goes
            # quiet without frames is still failed.
            if now - self.cam_last > CAMERA_QUIET_S and s.health_since_failure > 0:
                self.cam_cleared = True
                self.cam_message = ("A camera stopped for a moment and came back. The cameras are "
                                    "restarted after this session.", "#ffd24d")
            elif now - self.cam_first >= CAMERA_STOP_AFTER_S:
                self.stop_recorder()
            else:
                # A recorder that prints rates lines also stops the session itself, after its stall timeout.
                stop_after = s.stall_s if s.rates_seen and s.stall_s > 0 else CAMERA_STOP_AFTER_S
                left = int(stop_after - (now - self.cam_first)) + 1
                if left > 0:
                    self.cam_message = (f"The cameras stopped. If they don't come back in {left} s, the "
                                        "session stops and the cameras are restarted.", "#ffd24d")
                else:
                    self.cam_message = ("The cameras stopped. Stopping the session to restart them...",
                                        "#ffd24d")
            return
        if s.path != self.recovered and not self.starting:
            self.recovered = s.path
            self.restart_cameras(auto=True)

    # ---------- USB ----------
    def usb_target(self) -> dict | None:
        if self.dry:
            return {"target": str(self.dry.usb), "device": "", "label": "DRY_RUN_USB"}
        return self.sticks[0] if len(self.sticks) == 1 else None

    def move_to_usb(self) -> None:
        target = self.usb_target()
        if target is None:
            text = "No USB stick" if not self.sticks else "More than one USB stick"
            self.message = (f"{text}: the session is kept on the robot.", "#ffd24d")
            return
        self.copying = True
        self.message = ("Saving the session to the USB stick... do not unplug.", "#ffd24d")

        def run() -> None:
            env = dict(os.environ, PARENT=str(self.parent))
            r = subprocess.run(["bash", str(HERE / "copy_to_usb.sh"), target["target"]], capture_output=True,
                               text=True, env=env)
            self.root.after(0, self.after_copy, r.returncode == 0, (r.stdout + r.stderr).strip())

        threading.Thread(target=run, daemon=True).start()

    def after_copy(self, ok: bool, out: str) -> None:
        self.copying = False
        if ok:
            self.message = ("Saved to the USB stick and checked. OK", "#7dff9a")
        else:
            last = out.splitlines()[-1] if out else ""
            self.message = (f"USB SAVE FAILED, data kept on the robot. Call support.\n{last[-150:]}", "#ff8080")

    def eject(self) -> None:
        target = self.usb_target()
        if target is None or self.dry:
            return
        if self.running() or self.copying:
            self.message = ("Wait until the session is saved before ejecting.", "#ffd24d")
            return
        disk = subprocess.run(["lsblk", "-no", "PKNAME", target["device"]], capture_output=True,
                              text=True).stdout.strip()
        r = subprocess.run(["udisksctl", "unmount", "-b", target["device"], "--no-user-interaction"],
                           capture_output=True, text=True)
        if r.returncode != 0:
            self.message = (f"Could not eject the stick. Call support.\n{(r.stderr or r.stdout).strip()[-150:]}",
                            "#ff8080")
            return
        if disk:
            subprocess.run(["udisksctl", "power-off", "-b", f"/dev/{disk}", "--no-user-interaction"],
                           capture_output=True)
        self.usb_checked = 0.0
        self.message = (f"USB stick {target['label']} ejected. SAFE TO UNPLUG.", "#7dff9a")

    # ---------- loop ----------
    def tick(self) -> None:
        # An error in one update is printed to operator_app.log (once while it repeats), and the next
        # update still runs, so the screen keeps following the session.
        try:
            self.update_screen()
        except Exception:
            err = traceback.format_exc()
            if err != self.last_error:
                print(err, flush=True)
                self.last_error = err
        self.root.after(POLL_MS, self.tick)

    def update_screen(self) -> None:
        running = self.running()
        log = newest_log(self.parent)
        # A log last written before this app started, with no recorder running, belongs to a
        # session from before a power cycle or an app restart. Its errors were shown then, so the
        # screen starts clean and follows the next session. The start time is worked out from the
        # monotonic clock because after a boot the app can start before chrony sets the clock.
        started = time.time() - (time.monotonic() - self.started_mono)
        if log is not None and not running and log.stat().st_mtime < started:
            log = None
        if log is not None and (self.session is None or log != self.session.path):
            self.session = Session(log, self.dry.robot_config if self.dry else Path(self.cfg["robot_config"]))
            self.cam_seen, self.cam_first, self.cam_last, self.cam_cleared = 0, 0.0, 0.0, False
            self.stop_sent = self.stop_began = None
            self.killed = False
        if self.session is not None:
            self.session.update()
        self.watch_cameras(running)
        state, big, mid, small = describe(self.session, running)
        self.state = state
        if self.session is not None and self.session.practice:
            small = "PRACTICE - not saved\n" + small

        if running and self.page not in ("live", "tune"):
            self.show("tune" if self.tuning else "live")
        if self.page in ("home", "live"):
            color, fg = COLORS[state], TEXT[state]
            self.panel.configure(bg=color)
            for label, text in ((self.p_big, big), (self.p_mid, mid), (self.p_small, small)):
                label.configure(text=text, bg=color, fg=fg)
            self.refresh_problems()
        if self.page == "tune":
            self.refresh_tune(running)
            if not running and not self.starting:
                self.tuning = None
                self.show("home")
        if self.page == "live":
            self.refresh_live_box()
            self.refresh_rates()
            if not running and not self.starting:
                self.show("home")
        if self.page == "home":
            ok, why = self.can_start()
            self.start_btn.configure(state="normal" if ok else "disabled",
                                     bg=COLORS["RECORDING"] if ok else DISABLED)
            self.why_label.configure(text=why)
            can = self.can_restart_cameras()
            self.cam_btn.configure(state="normal" if can else "disabled", bg=BLUE if can else DISABLED)

        if self.was_running and not running and not self.last_session_practice:
            self.move_to_usb()
        self.was_running = running

        if time.time() - self.usb_checked > USB_POLL_S:
            self.usb_checked = time.time()
            self.sticks = [] if self.dry else usb_sticks()
            target = self.usb_target()
            if target is None:
                text = "USB: NONE plugged in.\nSessions stay on the robot." if not self.sticks else \
                    "USB: more than one stick.\nLeave only one."
            else:
                free = shutil.disk_usage(target["target"]).free / 1e9
                text = f"USB: {target['label']}\n{free:.0f} GB free, about {free / GB_PER_HOUR:.0f} h"
            self.usb_label.configure(text=text)
            can_eject = target is not None and not self.dry and not running and not self.copying
            self.eject_btn.configure(state="normal" if can_eject else "disabled",
                                     bg=LIGHT if can_eject else DISABLED)
        self.msg_label.configure(text=self.message[0], fg=self.message[1])
        self.cam_label.configure(text=self.cam_message[0], fg=self.cam_message[1])


if __name__ == "__main__":
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--dry-run", action="store_true", help="fake session for screen tests; no robot, no USB")
    ap.add_argument("--dry-camera-fault", action="store_true",
                    help="with --dry-run: the first episode's cameras fail, to test the camera recovery")
    ap.add_argument("--dry-stop-hangs", action="store_true",
                    help="with --dry-camera-fault: the stop never finishes, to test the kill")
    ap.add_argument("--size", help="windowed WxH instead of fullscreen, for testing")
    args = ap.parse_args()
    size = tuple(int(v) for v in args.size.split("x")) if args.size else None
    dry = DryRun(args.dry_camera_fault, args.dry_stop_hangs) if args.dry_run else None
    OperatorApp(dry, size).root.mainloop()
