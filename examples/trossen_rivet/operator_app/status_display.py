#!/usr/bin/env python3
"""Session status for the Rivet operator, driven by the trossen_rivet recorder's session log.

Follows the newest <name>_<date>_<time>.log in PARENT/logs (switching when a new session starts),
using the "[status] <time> <what>" lines the recorder prints:
    green   RECORDING   episode n of N, time left in the episode
    yellow  RESET       time left in the reset (also after a re-record)
    blue    GET READY   the reset was skipped from the screen; the next episode starts in seconds
    red     STOPPED     after "stopping", when the recorder exited, or the recorder is gone
    gray    STARTING    connecting to the hardware and moving to the start pose
Known errors in the log (camera did not open, arm limit, lift, base, ...) become short plain-language
lines in Session.problems, for the operator to see and write on the error log sheet.
Session.failed lists the episodes the recorder failed ("[session] episode <n> FAILED: ..."): a camera
stopped during them, so the recorder kept their file as <id>.mcap.failed, out of the dataset. The
screen counts them from 1.
Session.camera_failures counts the log lines that mean the cameras stopped working, and
Session.health_since_failure counts the camera FPS health lines printed after the newest of them (the
recorder prints them only while frames arrive). operator_app.py uses both to restart the camera service.
Session.rates holds the newest "[rates] <stream>=<records per second> ..." line, which the recorder prints
once a second while an episode records, and Session.rate_rows() pairs each rate with the rate the robot
config asks for. A camera stream at 0 in CAMERA_ZERO_LINES rate lines in a row counts as a camera failure.
Session.stall_s is the robot config's session.camera_stall_timeout: how long a camera may send no
frames before the recorder stops the session and fails the episode.
It only reads the log, so it cannot affect the recording. Run alone it is a fullscreen status
screen (Esc or q closes it); operator_app.py imports Session, newest_log and describe from here.

    DISPLAY=:0 python3 status_display.py [PARENT]
"""

import json
import math
import re
import subprocess
import sys
import time
import tkinter as tk
from datetime import datetime
from pathlib import Path

DEFAULT_PARENT = Path.home() / "rivet_sdk_collection"
POLL_MS = 250
COLORS = {"RECORDING": "#14a83c", "RESET": "#f2c200", "NEXT": "#1f5fbf", "STOPPED": "#c8102e", "STARTING": "#555555"}
TEXT = {"RECORDING": "white", "RESET": "black", "NEXT": "white", "STOPPED": "white", "STARTING": "white"}
STALE_S = 10  # a log idle this long with no recorder running is a stopped session
# The recorder's session.camera_stall_timeout when the robot config does not set it.
DEFAULT_STALL_S = 15.0

TS = re.compile(r"(\d{4}-\d{2}-\d{2} \d{2}:\d{2}:\d{2})")
STATUS = re.compile(r"^\[status\] (\d{4}-\d{2}-\d{2} \d{2}:\d{2}:\d{2}) (\w+)(.*)$")
FIELD = re.compile(r"(\w+)=(\d+)")
SESSION_LOG = re.compile(r"[a-z0-9_]+_\d{8}_\d{4}\.log")  # not the _mem.csv / _tegrastats.log files

BASE_FAULT = "The base faulted and its wheels lost power. Power cycle the Rivet, then start a new session."
# The recorder clears a fault latched before the session and starts the base again, printing this
# before each try. A try that fails prints "critical fault" again, so BASE_FAULT comes back, and the
# last one leaves it on screen.
BASE_FAULT_CLEARED = re.compile(r"clearing latched faults and retrying")

# Known errors: (pattern, what the operator sees). The first match on a line wins. {cam} is the camera
# the line names by serial, {arm} the arm or Glide the line names by address, {stream} the stream the
# line names by id; a pattern with named groups gives that name in group "id". {episode} is group "ep",
# an episode number, counted from 1 as on screen.
PROBLEMS = [
    (re.compile(r"Failed to open ZED camera S/N (\d+)"), "Camera {cam} did not open."),
    (re.compile(r"\[session\] camera '(\w+)' sent no frames"),
     "The {stream} stopped, so the session was stopped."),
    (re.compile(r"\[session\] episode (?P<ep>\d+) FAILED: camera '(?P<id>\w+)'.*could not be moved out"),
     "EPISODE {episode} FAILED: the {stream} stopped. Its file is still with the data: tell an engineer."),
    (re.compile(r"\[session\] episode (?P<ep>\d+) FAILED: camera '(?P<id>\w+)'"),
     "EPISODE {episode} FAILED: the {stream} stopped. This episode does not count."),
    (re.compile(r"\[ZedPushProducer\] grab\(\) failed"), "The cameras stopped sending pictures."),
    (re.compile(r"illegal memory access|CANNOT_START_CAMERA_STREAM"), "The camera system crashed."),
    (re.compile(r"^\[operator_app\] .* recorder killed"),
     "The session was stuck stopping and was ended. Its last episode file needs mcap recover."),
    (re.compile(r"lost contact with the arm screen"), "An arm lost contact with its screen. Do the red arm steps (sheet 4)."),
    (re.compile(r"Joint limit exceeded|velocity limit exceeded"),
     "An arm went past a limit and stopped. Do the red arm steps (sheet 4)."),
    (re.compile(r"Failed to connect to the arm controller's TCP server at ([\d.]+)"),
     "Cannot reach the {arm}. Check its power switch and cable."),
    (re.compile(r"bumper pressed"), "The bumper was pressed, so the base stopped."),
    (re.compile(r"critical fault"), BASE_FAULT),
    (re.compile(r"is e-stopped|emergency.stop"), "The base stopped. Check that the E-stop is released."),
    (re.compile(r"lift is not homed"), "The lift is not ready. Power cycle the Rivet."),
    (re.compile(r"lift did not reach its staged position"), "The lift could not reach the middle. Check that nothing blocks it."),
    (re.compile(r"odometry did not reset"),
     "The base was still moving when the episode started. Keep it still, then start the session again."),
    (re.compile(r"base failed to configure"), "The base did not start. Check the E-stop, then power cycle the Rivet."),
    (re.compile(r"staging failed"), "The robot could not move to its start pose. Tell an engineer."),
    (re.compile(r"WARNING: could not apply arm tolerances"), "Arm settings were not applied. Tell an engineer."),
]
# Lines that mean the cameras stopped working: one did not open, grab() failed, or the camera stack crashed.
CAMERA_FAILURE = re.compile(r"Failed to open ZED camera|\[ZedPushProducer\] grab\(\) failed|"
                            r"illegal memory access|CANNOT_START_CAMERA_STREAM|"
                            r"\[session\] camera '\w+' sent no frames")
# Each camera prints this about every 10 s while it delivers frames, and stops when grab() fails.
CAMERA_HEALTH = re.compile(r"\[ZedPushProducer\] FPS health:")
EPISODE_FAILED = re.compile(r"\[session\] episode (\d+) FAILED: ")
RATES = re.compile(r"\[rates\](.*)")
# trossen_rivet --haptics-live: "[haptics] <arm> twist=.. grip=.. trig_vel=.. trig_n=.. osc=0|1 marks=<n>",
# "[haptics] applied seq=<n>" and "[haptics] reload failed seq=<n>: <why>".
HAPTICS_READOUT = re.compile(r"^\[haptics\] (\w+) (twist=.*)$")
HAPTICS_FIELD = re.compile(r"(\w+)=(-?[\d.]+)")
HAPTICS_APPLIED = re.compile(r"^\[haptics\] applied seq=(\d+)")
HAPTICS_FAILED = re.compile(r"^\[haptics\] reload failed seq=\S+: (.*)$")
HAPTICS_HISTORY = 600  # readout lines kept per arm: 60 s
RATE = re.compile(r"([\w.-]+)=([\d.]+)")
CAMERA_ZERO_LINES = 3  # a camera stream at 0 in this many rate lines in a row counts as a camera failure
RATES_STALE_S = 3  # rates read longer ago than this show as unknown
MIN_SHOWN_HZ = 5  # streams polled slower than this (host health) are not shown: their 1 s counts jump
# Any other failure line, minus the noise of a normal shutdown.
FAILURE = re.compile(r"^(?:Error: |terminate called|.*what\(\): )(.+)")
NOT_A_PROBLEM = re.compile(r"spd-say")
MAX_PROBLEMS = 4  # newest first on screen; the full log stays in PARENT/logs
# Plain names for the ids in the robot config.
CAMERA_NAMES = {"camera_main": "head", "camera_left": "left wrist", "camera_right": "right wrist"}
ARM_NAMES = {"follower_left": "left arm", "follower_right": "right arm",
             "glide_left": "left Glide", "glide_right": "right Glide"}
STREAM_NAMES = {"camera_main": "head camera", "camera_main_right": "head camera, right eye",
                "camera_left": "left wrist camera", "camera_left_right": "left wrist camera, right eye",
                "camera_right": "right wrist camera", "camera_right_right": "right wrist camera, right eye",
                **ARM_NAMES, "follower_left_command": "left arm commands",
                "follower_right_command": "right arm commands", "trossen_base": "base",
                "trossen_base_imu": "base IMU", "trossen_base_command": "base commands"}

# The recorder itself (the trossen_rivet program), not shells or ssh commands whose command line
# merely mentions it.
RECORDER = r"^[^ ]*/trossen_rivet( |$)"


def robot_names(robot_config: Path | None) -> tuple[dict[str, str], dict[str, str]]:
    """Camera name by serial and arm name by IP address, from the robot config the recorder runs."""
    if robot_config is None:
        return {}, {}
    hw = json.loads(robot_config.read_text())["hardware"]
    cameras = {str(c["serial_number"]): CAMERA_NAMES.get(c["id"], c["id"]) for c in hw.get("cameras", [])}
    arms = {a["ip_address"]: ARM_NAMES.get(i, i) for i, a in hw.get("arms", {}).items()}
    return cameras, arms


def expected_rates(robot_config: Path | None) -> tuple[dict[str, float | None], set[str]]:
    """Records per second each recorded stream should reach, by stream id with the cameras first, and
    the camera stream ids, from the robot config the recorder runs. The rate is None for the base IMU,
    which sends every sample it has buffered on each poll."""
    if robot_config is None:
        return {}, set()
    cfg = json.loads(robot_config.read_text())
    cams = cfg["hardware"].get("cameras", [])
    fps = {c["id"]: float(c.get("fps", 30)) for c in cams}
    right = {c["id"] for c in cams if c.get("capture_right")}
    cameras: dict[str, float | None] = {}
    others: dict[str, float | None] = {}
    for p in cfg.get("producers", []):
        sid, kind, hz = p.get("stream_id"), p.get("type", ""), p.get("poll_rate_hz")
        if sid is None or kind == "log_capture":
            continue
        if kind == "zed_camera":
            cam = p.get("hardware_id", sid)
            cameras[sid] = fps.get(cam, 30.0)
            if cam in right:
                cameras[sid + "_right"] = cameras[sid]
        elif kind == "trossen_base_imu":
            others[sid] = None
        elif hz and hz >= MIN_SHOWN_HZ:
            # The recorder's scheduler rounds each poll period down to whole milliseconds.
            others[sid] = 1000 / math.floor(1000 / hz)
    return cameras | others, set(cameras)


def stall_timeout(robot_config: Path | None) -> float:
    """Seconds a camera may send no frames before the recorder stops the session and fails the episode:
    session.camera_stall_timeout in the robot config the recorder runs. 0 means the recorder never does."""
    if robot_config is None:
        return DEFAULT_STALL_S
    session = json.loads(robot_config.read_text()).get("session", {})
    return float(session.get("camera_stall_timeout", DEFAULT_STALL_S))


def recorder_pids() -> list[int]:
    out = subprocess.run(["pgrep", "-f", RECORDER], capture_output=True, text=True).stdout
    return [int(p) for p in out.split()]


def recorder_running() -> bool:
    return bool(recorder_pids())


class Session:
    """State parsed from one session log, read incrementally."""

    def __init__(self, path: Path, robot_config: Path | None = None):
        self.path = path
        self.cameras, self.arms = robot_names(robot_config)
        self.offset = 0
        self.partial = ""
        self.name = path.stem
        self.practice = path.stem.startswith("practice_")
        self.total = self.ep_s = self.reset_s = None
        self.state = "STARTING"
        self.episode = None
        self.redo = False  # the reset follows a re-record, so the same episode comes next
        self.since = datetime.now()
        self.exited = False
        self.problems: list[str] = []  # "HH:MM what happened", oldest first, no repeats
        self.camera_failures = 0  # lines matching CAMERA_FAILURE so far
        self.health_since_failure = 0  # CAMERA_HEALTH lines after the newest CAMERA_FAILURE line
        self.expected, self.camera_streams = expected_rates(robot_config)
        self.stall_s = stall_timeout(robot_config)
        self.failed: list[int] = []  # episodes the recorder failed, counted from 1
        self.rates: dict[str, float] = {}  # the newest [rates] line of the episode recording now
        self.rates_mono = 0.0  # time.monotonic() when it was read
        self.rates_seen = False  # the recorder printed a rates line in this session
        self.zero_lines: dict[str, int] = {}  # rate lines in a row with the camera stream at 0
        self.last_seen: datetime | None = None
        # Haptics tuning readout, per arm: the newest HAPTICS_HISTORY lines as dicts of floats, oldest first.
        self.haptics: dict[str, list[dict[str, float]]] = {}
        self.haptics_mono = 0.0  # time.monotonic() when the newest readout line was read
        self.haptics_total: dict[str, int] = {}  # readout lines read so far per arm, including dropped ones
        self.haptic_marks: list[tuple[str, int, float, float]] = []  # (arm, mark count, twist peak, grip peak)
        self.haptics_applied = -1  # newest settings seq the recorder applied
        self.haptics_error = ""  # the newest reload failure, cleared by the next applied seq

    def _note(self, line: str, when: datetime) -> None:
        """Add a problem if the line is a known error or any other failure."""
        if BASE_FAULT_CLEARED.search(line):
            self.problems = [p for p in self.problems if not p.endswith(BASE_FAULT)]
            return
        text = None
        for pattern, message in PROBLEMS:
            if m := pattern.search(line):
                groups = m.groupdict()
                # A serial, an IP address or a stream id, when the line has one.
                named = groups.get("id") or (m.group(1) if m.lastindex else None)
                cam = f"{self.cameras.get(named, 'camera')} ({named})" if named else "?"
                episode = int(groups["ep"]) + 1 if groups.get("ep") else "?"
                text = message.format(cam=cam, arm=self.arms.get(named, named),
                                      stream=STREAM_NAMES.get(named, named), episode=episode)
                break
        else:
            if (m := FAILURE.search(line)) and not NOT_A_PROBLEM.search(line):
                text = f"Error: {m.group(1)[:120]}"
        if text:
            self._add_problem(text, when)

    def _add_problem(self, text: str, when: datetime) -> None:
        if not any(p.endswith(text) for p in self.problems):
            self.problems.append(f"{when:%H:%M}  {text}")

    def _rates(self, rates: dict[str, float], when: datetime) -> None:
        """Keep the newest rates. A camera stream at 0 in CAMERA_ZERO_LINES lines in a row counts as a
        camera failure, for every line it stays at 0; a line with every camera above 0 counts as camera
        health, like an FPS health line."""
        self.rates, self.rates_mono, self.rates_seen = rates, time.monotonic(), True
        cams = [c for c in self.camera_streams if c in rates]
        for c in cams:
            self.zero_lines[c] = self.zero_lines.get(c, 0) + 1 if rates[c] == 0 else 0
        stopped = [c for c in cams if self.zero_lines[c] >= CAMERA_ZERO_LINES]
        if stopped:
            self.camera_failures += 1
            self.health_since_failure = 0
            for c in stopped:
                self._add_problem(f"The {STREAM_NAMES.get(c, c)} stopped.", when)
        elif cams and all(rates[c] > 0 for c in cams):
            self.health_since_failure += 1

    def rate_rows(self) -> list[tuple[str, float | None, float | None]]:
        """(plain name, records per second, expected records per second) for each stream the robot
        config records, or for each stream in the newest rates line when there is no robot config.
        The rate is None until the episode's first rates line and once the newest is RATES_STALE_S old;
        a stream missing from a fresh line sent nothing. The expected rate is None where it is unknown.
        Empty when the recorder prints no rates lines."""
        if not self.rates_seen:
            return []
        fresh = time.monotonic() - self.rates_mono <= RATES_STALE_S
        ids = list(self.expected) or list(self.rates)
        return [(STREAM_NAMES.get(i, i), self.rates.get(i, 0.0) if fresh else None, self.expected.get(i))
                for i in ids]

    def _haptics(self, arm: str, fields: dict[str, float]) -> None:
        """Keep a readout line; a rise in the mark count records the twist and grip peaks of the last
        second as a mark."""
        lines = self.haptics.setdefault(arm, [])
        before = lines[-1]["marks"] if lines else fields.get("marks", 0.0)
        lines.append(fields)
        del lines[:-HAPTICS_HISTORY]
        self.haptics_total[arm] = self.haptics_total.get(arm, 0) + 1
        self.haptics_mono = time.monotonic()
        if fields.get("marks", 0.0) > before:
            recent = lines[-10:]
            self.haptic_marks.append((arm, int(fields["marks"]), max(r.get("twist", 0.0) for r in recent),
                                      max(r.get("grip", 0.0) for r in recent)))

    def _status(self, what: str, fields: dict[str, int], when: datetime) -> None:
        if what == "session":
            self.total = fields.get("episodes") or None
            self.ep_s = fields.get("episode_s")
            self.reset_s = fields.get("reset_s")
        elif what == "recording":
            self.state, self.episode, self.since = "RECORDING", fields.get("episode", 0), when
            self.rates, self.rates_mono, self.zero_lines = {}, 0.0, {}
        elif what == "reset":
            self.state, self.since = "RESET", when
            self.redo = bool(fields.get("rerecord"))
        elif what == "stopping":
            self.state, self.since = "STOPPED", when
        elif what == "exited":
            self.state, self.exited = "STOPPED", True

    def update(self) -> None:
        # A log deleted by hand keeps the state parsed so far.
        try:
            with self.path.open(errors="replace") as f:
                f.seek(self.offset)
                chunk = self.partial + f.read()
                self.offset = f.tell()
        except FileNotFoundError:
            return
        lines = chunk.split("\n")
        self.partial = lines.pop()  # a line still being written is parsed on the next poll
        for line in lines:
            ts = TS.search(line)
            if ts:
                self.last_seen = datetime.strptime(ts.group(1), "%Y-%m-%d %H:%M:%S")
            when = self.last_seen or datetime.now()  # a line with no time of its own gets the last one
            if m := STATUS.match(line):
                self._status(m.group(2), {k: int(v) for k, v in FIELD.findall(m.group(3))}, when)
            elif m := RATES.search(line):
                self._rates({k: float(v) for k, v in RATE.findall(m.group(1))}, when)
            elif m := HAPTICS_READOUT.match(line):
                self._haptics(m.group(1), {k: float(v) for k, v in HAPTICS_FIELD.findall(m.group(2))})
            elif m := HAPTICS_APPLIED.match(line):
                self.haptics_applied, self.haptics_error = int(m.group(1)), ""
            elif m := HAPTICS_FAILED.match(line):
                self.haptics_error = m.group(1)
            else:
                if CAMERA_FAILURE.search(line):
                    self.camera_failures += 1
                    self.health_since_failure = 0
                elif CAMERA_HEALTH.search(line):
                    self.health_since_failure += 1
                elif m := EPISODE_FAILED.search(line):
                    self.failed.append(int(m.group(1)) + 1)
                self._note(line, when)


def newest_log(parent: Path) -> Path | None:
    logs = [p for p in (parent / "logs").glob("*.log") if SESSION_LOG.fullmatch(p.name)]
    return max(logs, key=lambda p: p.stat().st_mtime) if logs else None


def describe(s: Session | None, running: bool) -> tuple[str, str, str, str]:
    """Return (state, big text, middle text, small text) for a session."""
    if s is None:
        return "STOPPED", "STOPPED", "no session yet", ""
    state = s.state
    try:
        idle = time.time() - s.path.stat().st_mtime
    except FileNotFoundError:
        idle = float("inf")
    if state != "STOPPED" and not running and (state != "STARTING" or idle > STALE_S):
        state = "STOPPED"
    elapsed = int((datetime.now() - s.since).total_seconds())
    ep = f"EPISODE {s.episode + 1}" + (f" / {s.total}" if s.total else "") if s.episode is not None else ""
    if state == "RECORDING":
        left = max((s.ep_s or 0) - elapsed, 0)
        return state, "RECORDING", f"{ep}\n{left // 60}:{left % 60:02d} left", s.name
    # Episodes count from 0 in the log and from 1 on screen; a re-record repeats the number.
    nxt = s.episode + (1 if s.redo else 2) if s.episode is not None else 1
    if state == "RESET":
        left = max((s.reset_s or 0) - elapsed, 0)
        redo = "REDO " if s.redo else ""
        return state, "RESET", f"next: {redo}EPISODE {nxt}\n{left // 60}:{left % 60:02d} left", s.name
    if state == "NEXT":
        return state, "GET READY", f"EPISODE {nxt}\nstarting soon", s.name
    if state == "STARTING":
        if s.problems:
            return "STOPPED", "ERROR", "could not\nstart", s.name
        return state, "STARTING", "connecting...", s.name
    if s.failed:
        done = "episode failed:\nsee below"
    else:
        done = "error:\nsee below" if s.problems else "session done"
    return state, "STOPPED", done if (s.exited or not running) else "saving...", s.name


class StatusScreen:
    def __init__(self, parent: Path) -> None:
        self.parent = parent
        self.root = tk.Tk()
        self.root.title("Rivet session status (SDK)")
        self.root.attributes("-fullscreen", True)
        self.root.configure(cursor="none")
        self.root.bind("<Escape>", lambda _: self.root.destroy())
        self.root.bind("q", lambda _: self.root.destroy())
        # Negative sizes are pixels; sized so "RECORDING" fits the narrower screen side.
        w = min(self.root.winfo_screenwidth(), self.root.winfo_screenheight())
        self.big = tk.Label(self.root, font=("DejaVu Sans", -(w // 7), "bold"))
        self.mid = tk.Label(self.root, font=("DejaVu Sans", -(w // 12), "bold"))
        self.small = tk.Label(self.root, font=("DejaVu Sans", -(w // 32)))
        for label in (self.big, self.mid, self.small):
            label.pack(expand=True)
        self.session: Session | None = None
        self.tick()

    def tick(self) -> None:
        log = newest_log(self.parent)
        if log is not None and (self.session is None or log != self.session.path):
            self.session = Session(log)
        if self.session is not None:
            self.session.update()
        state, big, mid, small = describe(self.session, recorder_running())
        color, fg = COLORS[state], TEXT[state]
        self.root.configure(bg=color)
        for label, text in ((self.big, big), (self.mid, mid), (self.small, small)):
            label.configure(text=text, bg=color, fg=fg)
        self.root.after(POLL_MS, self.tick)


if __name__ == "__main__":
    StatusScreen(Path(sys.argv[1]) if len(sys.argv) > 1 else DEFAULT_PARENT).root.mainloop()
