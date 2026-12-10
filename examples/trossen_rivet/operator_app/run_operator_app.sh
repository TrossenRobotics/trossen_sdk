#!/usr/bin/env bash
# Start the SDK operator app fullscreen on the Rivet's touchscreen, in tmux session 'sdk_operator'.
# Refuses while the LeRobot operator app (tmux session 'operator') is up: both are fullscreen on
# the same screen. Stop that one first with: tmux kill-session -t operator
cd "$(dirname "$(readlink -f "$0")")"
if tmux has-session -t operator 2>/dev/null; then
  echo "The LeRobot operator app is running (tmux session 'operator'). Stop it first:" >&2
  echo "  tmux kill-session -t operator" >&2
  exit 1
fi
tmux has-session -t sdk_operator 2>/dev/null && { echo "Already running: tmux attach -t sdk_operator"; exit 0; }
# XMODIFIERS=@im=none: with the IBus input method, the window taking focus opens GNOME's on-screen
# keyboard over the bottom of the app. The app takes no typed input.
tmux new-session -d -s sdk_operator -c "$PWD" \
  "XMODIFIERS=@im=none DISPLAY=:0 XAUTHORITY=\$HOME/.Xauthority python3 operator_app.py 2>&1 | tee -a operator_app.log"
echo "Started in tmux session 'sdk_operator'."
