#!/usr/bin/env bash
# One data collection session with the SDK recorder (started by start_session.sh inside tmux; needs
# PARENT, D, ROOT, NUM, EP_S, RESET_S, TASK, RECORDER, ROBOT_CONFIG; PRACTICE=1 deletes the recording
# afterwards; HAPTICS_LIVE and HAPTICS_MARKS turn on live haptics tuning).
# trossen_rivet writes one MCAP per episode into ROOT: both eyes of the head ZED X Mini and of both
# wrist ZED X Nanos, 1920x1200 at 30 fps, hardware H.265, arms, Glides, base, IMU, commands and logs.
set -uo pipefail
: "${PARENT:?}" "${D:?}" "${ROOT:?}" "${NUM:?}" "${EP_S:?}" "${RESET_S:?}" "${TASK:?}" "${RECORDER:?}" "${ROBOT_CONFIG:?}"
LOG="$PARENT/logs/$D"

# DEPLOYED_VERSION sits at the top of the SDK tree the robot config belongs to.
VERSION_FILE="$(dirname "$ROBOT_CONFIG")/../../DEPLOYED_VERSION"
echo "== Recorder: $RECORDER ($(cat "$VERSION_FILE" 2>/dev/null || echo 'version unknown'))"
# The arm tolerances come from arm_limits.py, the same file and command the LeRobot sessions use.
if ~/ali/lerobot_trossen/.venv/bin/python ~/ali/rivet_scripts/arm_limits.py apply >"${LOG}_arm_limits.log" 2>&1; then
  echo "== Arm tolerances applied"
else
  echo "== WARNING: could not apply arm tolerances"
fi
tegrastats --interval 5000 --logfile "${LOG}_tegrastats.log" &
TS=$!
# Kernel messages (the GMSL camera driver and capture errors) and the two camera daemons, kept with the
# session. The robot's journal can't be relied on for them: it boots with its clock at 1969 until chrony
# syncs, so a boot's entries sort as the oldest and are deleted first when the journal reaches its size cap.
journalctl --follow --no-pager --output=short-iso --since=now \
  _TRANSPORT=kernel + _SYSTEMD_UNIT=nvargus-daemon.service + _SYSTEMD_UNIT=zed_x_daemon.service \
  > "${LOG}_kernel.log" 2>&1 &
JK=$!
(
  echo "time,mem_available_mb,swap_used_mb,recorder_rss_mb"
  while sleep 2; do
    P=$(pgrep -nf '^[^ ]*/trossen_rivet( |$)')
    avail=$(awk '/MemAvailable/{print int($2/1024)}' /proc/meminfo)
    swap=$(free -m | awk '/Swap/{print $3}')
    rss=""
    [ -n "$P" ] && rss=$(ps -o rss= -p "$P" | awk '{print int($1/1024)}')
    echo "$(date +%T),$avail,$swap,$rss"
  done
) > "${LOG}_mem.csv" &
MW=$!

echo "== Recording $D: $NUM episode(s) of up to ${EP_S}s, reset ${RESET_S}s -> $ROOT"
TUNING=()
if [ -n "${HAPTICS_LIVE:-}" ]; then
  TUNING=(--haptics-live "$HAPTICS_LIVE")
  [ -n "${HAPTICS_MARKS:-}" ] && TUNING+=(--haptics-marks "$HAPTICS_MARKS")
fi
"$RECORDER" --config "$ROBOT_CONFIG" "${TUNING[@]}" \
  --set "backend.root=$(dirname "$ROOT")" --set "backend.dataset_id=$D" \
  --set "backend.task_description=$TASK" \
  --set "session.max_episodes=$NUM" --set "session.max_duration=$EP_S" --set "session.reset_duration=$RESET_S" \
  2>&1 | tee "${LOG}.log"
status=${PIPESTATUS[0]}
kill $TS $MW $JK 2>/dev/null
echo "== Finished (exit $status): $ROOT"
if [ "${PRACTICE:-0}" = "1" ]; then
  rm -rf -- "$ROOT"
  echo "== Practice run: recording deleted ($ROOT)"
fi
