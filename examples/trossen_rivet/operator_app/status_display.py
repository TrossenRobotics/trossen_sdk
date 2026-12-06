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
It only reads the log, so it cannot affect the recording. Run alone it is a fullscreen status
screen (Esc or q closes it); operator_app.py imports Session, newest_log and describe from here.

    DISPLAY=:0 python3 status_display.py [PARENT]
"""

import json
import re
import subprocess
import sys
import time
import tkinter as tk
from datetime import datetime
from pathlib import Path

DEFAULT_PARENT = Path.home() / "aktoria_sdk_collection"
POLL_MS = 250
COLORS = {"RECORDING": "#14a83c", "RESET": "#f2c200", "NEXT": "#1f5fbf", "STOPPED": "#c8102e", "STARTING": "#555555"}
TEXT = {"RECORDING": "white", "RESET": "black", "NEXT": "white", "STOPPED": "white", "STARTING": "white"}
STALE_S = 10  # a log idle this long with no recorder running is a stopped session

TS = re.compile(r"(\d{4}-\d{2}-\d{2} \d{2}:\d{2}:\d{2})")
STATUS = re.compile(r"^\[status\] (\d{4}-\d{2}-\d{2} \d{2}:\d{2}:\d{2}) (\w+)(.*)$")
FIELD = re.compile(r"(\w+)=(\d+)")
SESSION_LOG = re.compile(r"[a-z0-9_]+_\d{8}_\d{4}\.log")  # not the _mem.csv / _tegrastats.log files

# Known errors: (pattern, what the operator sees). The first match on a line wins. {cam} is the camera
# the line names by serial, {arm} the arm or Glide the line names by address.
PROBLEMS = [
    (re.compile(r"Failed to open ZED camera S/N (\d+)"),
     "Camera {cam} did not open. Check its cable, then power cycle the Rivet."),
    (re.compile(r"\[ZedPushProducer\] grab\(\) failed"),
     "A camera stopped sending pictures. Power cycle the Rivet if it happens again."),
    (re.compile(r"illegal memory access|CANNOT_START_CAMERA_STREAM"),
     "The camera system crashed. Restart the Rivet before the next session."),
    (re.compile(r"lost contact with the arm screen"), "An arm lost contact with its screen. Do the red arm steps (sheet 4)."),
    (re.compile(r"Joint limit exceeded|velocity limit exceeded"),
     "An arm went past a limit and stopped. Do the red arm steps (sheet 4)."),
    (re.compile(r"Failed to connect to the arm controller's TCP server at ([\d.]+)"),
     "Cannot reach the {arm}. Check its power switch and cable."),
    (re.compile(r"bumper pressed"), "The bumper was pressed, so the base stopped."),
    (re.compile(r"critical fault"),
     "The base faulted and its wheels lost power. Power cycle the Rivet, then start a new session."),
    (re.compile(r"is e-stopped|emergency.stop"), "The base stopped. Check that the E-stop is released."),
    (re.compile(r"lift is not homed"), "The lift is not ready. Power cycle the Rivet."),
    (re.compile(r"lift did not reach its staged position"), "The lift could not reach the middle. Check that nothing blocks it."),
    (re.compile(r"odometry did not reset"), "The base was not ready. Start the session again."),
    (re.compile(r"base failed to configure"), "The base did not start. Check the E-stop, then power cycle the Rivet."),
    (re.compile(r"staging failed"), "The robot could not move to its start pose. Tell an engineer."),
    (re.compile(r"WARNING: could not apply arm tolerances"), "Arm settings were not applied. Tell an engineer."),
]
# Any other failure line, minus the noise of a normal shutdown.
FAILURE = re.compile(r"^(?:Error: |terminate called|.*what\(\): )(.+)")
NOT_A_PROBLEM = re.compile(r"spd-say")
MAX_PROBLEMS = 4  # newest first on screen; the full log stays in PARENT/logs
# Plain names for the ids in the robot config.
CAMERA_NAMES = {"camera_main": "head", "camera_left": "left wrist", "camera_right": "right wrist"}
ARM_NAMES = {"follower_left": "left arm", "follower_right": "right arm",
             "glide_left": "left Glide", "glide_right": "right Glide"}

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
        self.last_seen: datetime | None = None

    def _note(self, line: str, when: datetime) -> None:
        """Add a problem if the line is a known error or any other failure."""
        text = None
        for pattern, message in PROBLEMS:
            if m := pattern.search(line):
                named = m.group(1) if m.lastindex else None  # a serial or an IP address, when the line has one
                cam = f"{self.cameras.get(named, 'camera')} ({named})" if named else "?"
                text = message.format(cam=cam, arm=self.arms.get(named, named))
                break
        else:
            if (m := FAILURE.search(line)) and not NOT_A_PROBLEM.search(line):
                text = f"Error: {m.group(1)[:120]}"
        if text and not any(p.endswith(text) for p in self.problems):
            self.problems.append(f"{when:%H:%M}  {text}")

    def _status(self, what: str, fields: dict[str, int], when: datetime) -> None:
        if what == "session":
            self.total = fields.get("episodes") or None
            self.ep_s = fields.get("episode_s")
            self.reset_s = fields.get("reset_s")
        elif what == "recording":
            self.state, self.episode, self.since = "RECORDING", fields.get("episode", 0), when
        elif what == "reset":
            self.state, self.since = "RESET", when
            self.redo = bool(fields.get("rerecord"))
        elif what == "stopping":
            self.state, self.since = "STOPPED", when
        elif what == "exited":
            self.state, self.exited = "STOPPED", True

    def update(self) -> None:
        with self.path.open(errors="replace") as f:
            f.seek(self.offset)
            chunk = self.partial + f.read()
            self.offset = f.tell()
        lines = chunk.split("\n")
        self.partial = lines.pop()  # a line still being written is parsed on the next poll
        for line in lines:
            ts = TS.search(line)
            if ts:
                self.last_seen = datetime.strptime(ts.group(1), "%Y-%m-%d %H:%M:%S")
            when = self.last_seen or datetime.now()  # a line with no time of its own gets the last one
            if m := STATUS.match(line):
                self._status(m.group(2), {k: int(v) for k, v in FIELD.findall(m.group(3))}, when)
            else:
                self._note(line, when)


def newest_log(parent: Path) -> Path | None:
    logs = [p for p in (parent / "logs").glob("*.log") if SESSION_LOG.fullmatch(p.name)]
    return max(logs, key=lambda p: p.stat().st_mtime) if logs else None


def describe(s: Session | None, running: bool) -> tuple[str, str, str, str]:
    """Return (state, big text, middle text, small text) for a session."""
    if s is None:
        return "STOPPED", "STOPPED", "no session yet", ""
    state = s.state
    idle = time.time() - s.path.stat().st_mtime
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
