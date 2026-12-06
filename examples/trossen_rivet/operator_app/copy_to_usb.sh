#!/usr/bin/env bash
# Move finished sessions (any task) from the rig to a USB stick: copy, verify byte-for-byte by reading the
# copy back from the stick, and only then delete that session's dataset from the rig. Logs are copied
# and kept on the rig. Refuses while a recorder is running (a live session is still being written).
#   bash ~/rivet_sdk_collection_app/copy_to_usb.sh              # the only stick under /media/$USER
#   bash ~/rivet_sdk_collection_app/copy_to_usb.sh /media/trossen/USB
set -euo pipefail
PARENT="${PARENT:-$HOME/aktoria_sdk_collection}"
if pgrep -af '^[^ ]*python[0-9.]* [^ ]*bin/lerobot-(rivet-record|record|teleoperate)( |$)|^[^ ]*/trossen_rivet( |$)'; then
  echo "A recorder is running (above); copy after the session ends." >&2
  exit 1
fi
USB="${1:-}"
if [ -z "$USB" ]; then
  # Live, writable mounts only: a stick pulled without unmounting leaves a dead mount behind.
  mounts=()
  while read -r target source; do
    [ -b "$source" ] && timeout 5 test -w "$target" && mounts+=("$target")
  done < <(findmnt -rn -o TARGET,SOURCE | grep "^/media/$USER/" || true)
  [ "${#mounts[@]}" -eq 1 ] || { echo "Found ${#mounts[@]} usable USB sticks under /media/$USER; pass the path." >&2; exit 1; }
  USB="${mounts[0]}"
fi
DEST="$USB/$(basename "$PARENT")"
mkdir -p "$DEST/logs"

# Hash a file reading it from the device, not from the page cache, so the check sees what the stick holds.
uncached_sha() {
  dd if="$1" iflag=nocache count=0 status=none
  dd if="$1" iflag=nocache bs=4M status=none | sha256sum | cut -d" " -f1
}

rsync -rt --no-perms --no-owner --no-group "$PARENT/logs/" "$DEST/logs/"
shopt -s nullglob
sessions=()
for s in "$PARENT"/*/; do
  [[ "$(basename "$s")" =~ _[0-9]{8}_[0-9]{4}$ ]] && sessions+=("$s")  # <name>_<date>_<time> datasets only
done
[ "${#sessions[@]}" -gt 0 ] || { echo "No session datasets in $PARENT; logs copied."; exit 0; }
for s in "${sessions[@]}"; do
  name=$(basename "$s")
  echo "== $name: copying ($(du -sh "$s" | cut -f1))"
  rsync -rt --info=progress2 --no-perms --no-owner --no-group "$s" "$DEST/$name/"
  sync -f "$DEST"
  echo "== $name: verifying every byte"
  bad=0
  n=0
  while IFS= read -r -d "" f; do
    rel=${f#"$s"}
    if [ ! -f "$DEST/$name/$rel" ] || [ "$(sha256sum "$f" | cut -d" " -f1)" != "$(uncached_sha "$DEST/$name/$rel")" ]; then
      echo "   MISMATCH: $rel" >&2
      bad=1
    fi
    n=$((n + 1))
  done < <(find "$s" -type f -print0)
  if [ "$bad" -ne 0 ]; then
    echo "== $name: verification FAILED; rig copy kept." >&2
    exit 1
  fi
  rm -rf -- "$s"
  echo "== $name: $n files byte-identical on the stick; deleted from the rig."
done
echo "USB free: $(df -h "$USB" | tail -1 | awk '{print $4}')"
