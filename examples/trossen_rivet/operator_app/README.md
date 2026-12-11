# Rivet operator app (SDK recorder)

A fullscreen touchscreen app for non-technical operators that records Rivet sessions with `trossen_rivet`.
It has the same screens, timings, people and tasks as `~/rivet_collection_app`; each episode is one MCAP file.

| File | What it does |
|---|---|
| `operator_app.py` | The app: HOME, LIFT check, MOVE, WHO, TASK, COUNT, SAFETY, LIVE. Moves finished real sessions to the USB stick, and recovers from camera faults (see below). `--dry-run --size 540x960` runs a fake session with no robot; add `--dry-camera-fault` for a camera that stops, and `--dry-stop-hangs` for a stop that never finishes |
| `status_display.py` | Turns the recorder's `[status]` lines into RECORDING, RESET, GET READY, STOPPED and STARTING, known errors and failed episodes into plain-language problems, and `[rates]` lines into the records-per-second box |
| `config.yaml` | People, tasks, timings, folders, the `trossen_rivet` program and its robot config. Reread at every START NEW SESSION |
| `start_session.sh` | Names the dataset, refuses while any recorder runs, starts `session_run.sh` in tmux session `sdk_session` |
| `session_run.sh` | Applies the arm tolerances with `~/ali/rivet_scripts/arm_limits.py apply`, logs `tegrastats`, memory, and the kernel and camera daemon messages (`<session>_kernel.log`), runs `trossen_rivet` |
| `copy_to_usb.sh` | Copies sessions to the stick, checks every file by SHA-256 read back from the stick, then deletes them from the Rivet. A failed episode's `<id>.mcap.failed` moves with its session like any other file |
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

## Camera faults

| When | The app |
|---|---|
| A camera fails: a `grab() failed` line, a camera at 0 in 3 `[rates]` lines in a row, or a camera that did not open | Shows the problem and a countdown |
| A camera has sent no frames for 3 s (`session.camera_stall_timeout` in the robot config) | Shows `EPISODE n FAILED: the ... camera stopped. This episode does not count.` `trossen_rivet` stops the session itself and fails the episode: it finishes the file with a `trossen_sdk_episode_result` metadata record, renames it `<id>.mcap.failed` so nothing that looks for `*.mcap` counts it, and prints `[session] episode <n> FAILED: camera '<id>' sent no frames for <t> s. Kept as <path>, not part of the dataset.` |
| The failures have lasted 20 s and the recorder is still recording | Sends `SIGINT`, which saves the episode as Ctrl+C does |
| The recorder is still stopping 30 s after the stop began | Sends `SIGKILL`. With a camera thread stuck in `grab()`, `ZedPushProducer::stop()` never returns. The last episode's MCAP then has no footer: the app adds an `[operator_app] ... recorder killed` line to the session log and shows that the file needs `mcap recover` |
| The recorder has exited | Runs `sudo -n /usr/bin/systemctl restart nvargus-daemon zed_x_daemon` (rivet-01's sudoers allows exactly this command without a password), then waits up to 40 s for the ZED SDK to list every camera serial in the robot config |

A camera that stops and comes back (no failures for 5 s, and frames arriving again) doesn't stop the session; the cameras are restarted after it. RESTART CAMERAS on HOME runs the same restart by hand while no session runs.

## Records per second

While an episode records, the LIVE page shows each stream's records per second from the recorder's `[rates]` lines: green near the rate the robot config asks for, yellow below 90% of it, red at 0, and `--` before the episode's first line. The expected rate is the camera's `fps`, or the producer's `poll_rate_hz` with the period rounded down to whole milliseconds (120 Hz shows as 125); the base IMU has none. The box stays hidden while the recorder prints no `[rates]` lines.

## TV camera view

With a `camera_view` block in `config.yaml`, the SAFETY page offers **TV camera view**: OFF, ALL, HEAD or WRISTS.
OFF is selected when the app starts, and the session records exactly as without the block.
Any other choice starts the recorder with `robot_config_session.json`: the robot config plus a `video_forward` block, written next to the app.
The recorder then sends its encoded camera video to `forward_port`, and `scripts/live_view_receiver/live_view_receiver.py` on the TV computer (`receiver`) shows it.
The app sends the layout to the receiver at the start, and the LIVE page has ALL, HEAD and WRISTS buttons to switch it during the session.
A TV that does not answer shows a yellow message; the recording does not depend on it.

## Handle buzz on wrist twist

With a `haptics` block in `config.yaml` (`leaders`: the Glide arm ids), the SAFETY page offers **Handle buzz when the wrist twists**: OFF or ON.
OFF is selected when the app starts.
ON adds `"haptics": {}` to each listed Glide in `robot_config_session.json`, so the Glide handle pulses when its follower's wrist twists: from 0.5 N*m, faster and stronger up to 2.0 N*m.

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

## Haptics tuning (TUNE HAPTICS)

HOME has TUNE HAPTICS when config.yaml has a `haptics` block. It runs a practice session (nothing recorded is kept) with the recorder's live tuning on (`trossen_rivet --haptics-live`), for one task at a time:

- WRIST BUZZ tunes when the handle buzzes as the follower's wrist twists; GRIPPER PUSH tunes how the trigger pushes back as the follower grips.
- QUIET 10 s: move freely touching nothing; the start threshold goes just above the noise measured.
- MARK START + HARDEST: do the task and press the MARK button (`haptics.marks`) where the feel should start, then where it should be strongest.
- FIND LIMIT (gripper): hold the object and squeeze and release; the push rises 1 N a second until the trigger chatters, and the strength limit is set to half that.
- START, FULL, STRENGTH and DAMPING buttons adjust by hand; every change reaches the robot within about 0.2 s.
- SAVE FOR TASK stores the task's profile in `~/.config/rivet_operator_app/haptic_profiles.json`. A real session of that task with haptics ON uses it.

The recorder stops the gripper push by itself when the trigger chatters (keeps only the hold-open force until the next episode) and refuses more than 40 N of trigger effort.
