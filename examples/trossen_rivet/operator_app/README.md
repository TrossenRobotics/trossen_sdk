# Rivet operator app (SDK recorder)

A fullscreen touchscreen app for non-technical operators that records Rivet sessions with `trossen_rivet`.
It has the same screens, timings, people and tasks as `~/rivet_collection_app`; each episode is one MCAP file.

| File | What it does |
|---|---|
| `operator_app.py` | The app: HOME, LIFT check, MOVE, WHO, TASK, COUNT, SAFETY, LIVE. Moves finished real sessions to the USB stick. `--dry-run --size 540x960` runs a fake session with no robot |
| `status_display.py` | Turns the recorder's `[status]` lines into RECORDING, RESET, GET READY, STOPPED and STARTING, and known errors into plain-language problems |
| `config.yaml` | People, tasks, timings, folders, the `trossen_rivet` program and its robot config. Reread at every START NEW SESSION |
| `start_session.sh` | Names the dataset, refuses while any recorder runs, starts `session_run.sh` in tmux session `sdk_session` |
| `session_run.sh` | Applies the arm tolerances with `~/ali/rivet_scripts/arm_limits.py apply`, logs `tegrastats` and memory, runs `trossen_rivet` |
| `copy_to_usb.sh` | Copies sessions to the stick, checks every file by SHA-256 read back from the stick, then deletes them from the Rivet |
| `run_operator_app.sh` | Starts the app in tmux session `sdk_operator`; refuses while the LeRobot app (tmux `operator`) is up |
| `rivet-sdk-operator-app.desktop` | Starts the app when the desktop starts; installed on the rig in `~/.config/autostart/`, with the LeRobot app's entry set to `Hidden=true` |

The animations in `anim/` are copied on the rig from `~/rivet_collection_app/anim` and are not in git.

## Left Glide buttons

| Button | Effect |
|---|---|
| RIGHT | Ends the episode early (it is saved), or ends the reset |
| LEFT | During an episode: drops it, then a reset, then records it again. During a reset: drops the episode just recorded and records it again |
| TOP, held 1 s | Saves the episode in progress and ends the session |

The SKIP RESET button on the screen sends `SIGUSR1` to `trossen_rivet`, which ends the reset.

## What `trossen_rivet` is given

`session_run.sh` runs the robot config with these overrides:

| Override | From |
|---|---|
| `backend.root`, `backend.dataset_id` | The session folder `<collection_folder>/<prefix>_<operator>_<YYYYMMDD>_<HHMM>` |
| `backend.task_description` | The task's `text`, written into every episode's metadata |
| `session.max_episodes`, `session.max_duration`, `session.reset_duration` | The episode count, `episode_s` and `reset_s` |

## Run

```bash
$ ~/rivet_sdk_collection_app/run_operator_app.sh
$ tmux attach -t sdk_operator        # the app's output; Ctrl+b d to leave
$ tmux attach -t sdk_session         # the recorder's output during a session
```

Session logs are in `<collection_folder>/logs/`; the recorder also writes `session_<UTC>.log` and one `.log` per episode inside the session folder.
