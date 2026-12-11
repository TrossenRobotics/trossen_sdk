#!/usr/bin/env bash
# Start a data collection session with the SDK recorder in tmux session 'sdk_session'
# (operator_app.py calls this). All settings come from the environment:
#   NUM       episodes                       EP_S / RESET_S  episode and reset length (s)
#   TASK      task text stored in the data   PREFIX          dataset name prefix, e.g. rivet_towel_fold
#   OPERATOR  name (optional)                PRACTICE=1      practice run: recorded, then deleted
#   PARENT    collection folder (logs go to PARENT/logs)     PRACTICE_DIR  where practice runs record
#   RECORDER  the trossen_rivet program      ROBOT_CONFIG    the robot config it runs with
#   HAPTICS_LIVE, HAPTICS_MARKS  optional: live haptics tuning (trossen_rivet --haptics-live/--haptics-marks)
# Dataset: <PREFIX>_[<operator>_]<date_time> (practice: practice_<...>).
# Writes PARENT/logs/<dataset>_session.json with the operator's name and the task id.
set -euo pipefail
: "${NUM:?}" "${EP_S:?}" "${RESET_S:?}" "${TASK:?}" "${PREFIX:?}" "${PARENT:?}" "${RECORDER:?}" "${ROBOT_CONFIG:?}"
OPERATOR_NAME="${OPERATOR:-}"
OPERATOR=$(echo "${OPERATOR:-}" | tr '[:upper:] -' '[:lower:]__' | tr -cd 'a-z0-9_')
PRACTICE="${PRACTICE:-0}"
PRACTICE_DIR="${PRACTICE_DIR:-$HOME/rivet_sdk_practice}"
[ -x "$RECORDER" ] || { echo "Recorder not found or not executable: $RECORDER" >&2; exit 1; }
[ -f "$ROBOT_CONFIG" ] || { echo "Robot config not found: $ROBOT_CONFIG" >&2; exit 1; }
# Either recorder owns every arm, camera and the base, so only one may run.
if pgrep -af '^[^ ]*python[0-9.]* [^ ]*bin/lerobot-(rivet-record|record|teleoperate)( |$)|^[^ ]*/trossen_rivet( |$)'; then
  echo "A recorder or teleop is already running (above); stop it first." >&2
  exit 1
fi
if tmux has-session -t sdk_session 2>/dev/null; then
  echo "tmux session 'sdk_session' already exists; attach with: tmux attach -t sdk_session" >&2
  exit 1
fi
D="${PREFIX}_${OPERATOR:+${OPERATOR}_}$(date +%Y%m%d_%H%M)"
if [ "$PRACTICE" = "1" ]; then
  D="practice_$D"
  ROOT="$PRACTICE_DIR/$D"
else
  ROOT="$PARENT/$D"
fi
[ ! -e "$ROOT" ] || { echo "$ROOT already exists; wait a minute and start again." >&2; exit 1; }
mkdir -p "$PARENT/logs" "$(dirname "$ROOT")"
# Who ran the session, for the upload station's leaderboard; moves to the stick with the other logs.
python3 -c 'import json, sys; print(json.dumps({"operator": sys.argv[1], "task": sys.argv[2], "recorder": "trossen_sdk"}))' \
  "$OPERATOR_NAME" "${PREFIX#rivet_}" > "$PARENT/logs/${D}_session.json"
here=$(dirname "$(readlink -f "$0")")
tmux new -d -s sdk_session env PARENT="$PARENT" D="$D" ROOT="$ROOT" NUM="$NUM" EP_S="$EP_S" RESET_S="$RESET_S" \
  TASK="$TASK" PRACTICE="$PRACTICE" RECORDER="$RECORDER" ROBOT_CONFIG="$ROBOT_CONFIG" \
  HAPTICS_LIVE="${HAPTICS_LIVE:-}" HAPTICS_MARKS="${HAPTICS_MARKS:-}" bash "$here/session_run.sh"
echo "Started $D ($NUM episode(s), ${EP_S}s, reset ${RESET_S}s) in tmux session 'sdk_session'."
