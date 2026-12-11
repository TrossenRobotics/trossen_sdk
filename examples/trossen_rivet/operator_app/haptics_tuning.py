"""Haptics tuning for the operator app: default values, per-task profiles, the live settings file the
recorder watches (trossen_rivet --haptics-live), and the Quiet and Mark arithmetic.

Two channels per Glide leader:
  twist  the follower's wrist twist (N*m) buzzes the handle: "haptics" block
  grip   the follower's grip effort (N) pushes back on the trigger: "gripper_feedback" block
Their keys and limits match ContactHapticsConfig and GripperFeedbackConfig in the SDK.
"""

import copy
import json
import os
import tempfile
from pathlib import Path

TWIST_DEFAULTS = {"twist_deadband_nm": 0.5, "twist_max_nm": 2.0, "intensity_floor": 0.31,
                  "intensity_max": 1.0, "pulse_min_hz": 2.0, "pulse_max_hz": 10.0}
GRIP_DEFAULTS = {"leader_max_n": 27.0, "follower_max_n": 87.5, "offset_n": 8.0, "contact_on_n": 0.0,
                 "contact_off_n": 0.0, "damping_n_s_per_rad": 0.0, "goal_time_s": 0.2,
                 "oscillation_speed_rad_s": 0.3, "oscillation_reversals": 6, "oscillation_window_s": 0.6}
# Gripper feedback present but pushing nothing: how a tuning session starts without a gripper profile.
GRIP_OFF = dict(GRIP_DEFAULTS, leader_max_n=0.0, offset_n=0.0)
# Gripper feedback when the operator turns it on while tuning: gentle and with no ramp. Damping starts at 0
# until its sign is checked on the rig: it must resist the trigger's motion, not follow it.
GRIP_START = dict(GRIP_DEFAULTS, leader_max_n=8.0, goal_time_s=0.0, damping_n_s_per_rad=0.0)
# Most effort the SDK lets the trigger push with (kMaxLeaderGripperEffortN): leader_max_n + offset_n.
MAX_TRIGGER_N = 40.0

# Module settings; the operator app's dry run points both into its own temporary folder.
PROFILES = Path.home() / ".config" / "rivet_operator_app" / "haptic_profiles.json"
LIVE_FILE = Path(tempfile.gettempdir()) / "rivet_haptics_live.json"

QUIET_S = 10  # length of the Quiet step
QUIET_MARGIN = 1.5  # the start threshold sits this far above the noise measured in Quiet
TWIST_FLOOR_NM = 0.15  # twist dead zone never below this
MARK_WINDOW_LINES = 10  # a mark takes the signal's peak over this many readout lines (1 s)


def load_profiles() -> dict:
    """{task id: {arm: {"haptics": {...}, "gripper_feedback": {...}}}} from PROFILES; empty when there is no
    file."""
    try:
        return json.loads(PROFILES.read_text())
    except FileNotFoundError:
        return {}


def save_profile(task_id: str, leaders: dict) -> None:
    """Store one task's leader blocks in PROFILES, replacing what that task had."""
    profiles = load_profiles()
    profiles[task_id] = leaders
    PROFILES.parent.mkdir(parents=True, exist_ok=True)
    write_atomic(PROFILES, profiles)


def task_blocks(task_id: str, arms: list[str], tuning: bool) -> dict:
    """Leader blocks for a session of this task: the task's profile, else the defaults. A tuning session
    always gets both blocks (the recorder can change values live, never add a block); a recording
    session gets gripper feedback only when the profile has it."""
    profile = load_profiles().get(task_id, {})
    out = {}
    for arm in arms:
        saved = profile.get(arm, {})
        blocks = {"haptics": dict(TWIST_DEFAULTS, **saved.get("haptics", {}))}
        if "gripper_feedback" in saved:
            blocks["gripper_feedback"] = dict(GRIP_DEFAULTS, **saved["gripper_feedback"])
        elif tuning:
            blocks["gripper_feedback"] = dict(GRIP_OFF)
        out[arm] = blocks
    return out


def write_atomic(path: Path, data: dict) -> None:
    """Write JSON so a reader never sees half a file."""
    tmp = path.with_name(path.name + ".tmp")
    tmp.write_text(json.dumps(data, indent=2) + "\n")
    os.replace(tmp, path)


def live_payload(seq: int, leaders: dict, mute_buzz: set[str]) -> dict:
    """The live settings file: every leader's blocks, with the buzz silenced on the arms in mute_buzz."""
    out = copy.deepcopy(leaders)
    for arm in mute_buzz:
        if arm in out:
            out[arm]["haptics"].update(intensity_floor=0.0, intensity_max=0.0)
    return {"seq": seq, "leaders": out}


def p99(values: list[float]) -> float:
    if not values:
        return 0.0
    ordered = sorted(values)
    return ordered[min(len(ordered) - 1, int(0.99 * len(ordered)))]


def apply_quiet(channel: str, blocks: dict, samples: list[float]) -> str:
    """Set the start threshold just above the noise in samples (peaks seen with nothing touched).
    Returns what changed, for the screen."""
    noise = p99(samples)
    if channel == "twist":
        h = blocks["haptics"]
        h["twist_deadband_nm"] = round(max(TWIST_FLOOR_NM, noise * QUIET_MARGIN), 3)
        h["twist_max_nm"] = round(max(h["twist_max_nm"], h["twist_deadband_nm"] + 0.2), 3)
        return f"noise {noise:.2f} N*m -> buzz starts at {h['twist_deadband_nm']:.2f} N*m"
    g = blocks["gripper_feedback"]
    g["contact_off_n"] = round(noise * QUIET_MARGIN, 1)
    g["contact_on_n"] = round(max(g["contact_on_n"], g["contact_off_n"] + 1.0), 1)
    g["follower_max_n"] = round(max(g["follower_max_n"], g["contact_on_n"] + 5.0), 1)
    return f"noise {noise:.1f} N -> push starts at {g['contact_on_n']:.1f} N"


def apply_marks(channel: str, blocks: dict, start: float, peak: float) -> str:
    """Set the start and full values from the two marks, never inside the Quiet noise. Returns what
    changed, for the screen."""
    if channel == "twist":
        h = blocks["haptics"]
        floor = h["twist_deadband_nm"]
        h["twist_deadband_nm"] = round(max(start, TWIST_FLOOR_NM), 3)
        note = ""
        if start < floor:
            h["twist_deadband_nm"] = floor
            note = f" (START {start:.2f} was inside the noise, kept {floor:.2f})"
        h["twist_max_nm"] = round(max(peak, h["twist_deadband_nm"] + 0.2), 3)
        return f"buzz {h['twist_deadband_nm']:.2f} to {h['twist_max_nm']:.2f} N*m{note}"
    g = blocks["gripper_feedback"]
    note = ""
    on = start
    if on < g["contact_off_n"] + 1.0:
        on = g["contact_off_n"] + 1.0
        note = f" (START {start:.1f} was inside the noise)"
    g["contact_on_n"] = round(on, 1)
    g["follower_max_n"] = round(max(peak, on + 5.0), 1)
    return f"push {g['contact_on_n']:.1f} to {g['follower_max_n']:.1f} N{note}"
