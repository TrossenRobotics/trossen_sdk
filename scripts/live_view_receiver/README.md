# Live view receiver

Shows a recorder's cameras on a TV.
The recorder sends the H.265 video it already encodes for the recording (`video_forward` in the backend config); this program decodes it on another computer and serves a 16:9 page: the first camera large on top, the others below.

## Recorder config

In the `backend` block:

```json
"video_forward": {"port": 8092, "streams": ["camera_main", "camera_left", "camera_right"]}
```

Video is sent only while an episode records; between episodes the page shows "waiting".

## Run

```bash
$ python3 -m pip install av pillow
$ python3 live_view_receiver.py --rig rivet-01.local
```

Open `http://<this computer>:8091/` on the TV.

Use the rig's `.local` name: the bare tailnet name routes the video through the rig's `tailscaled`, which costs the rig CPU time.

Decoding three 1920x1200 streams at 30 fps takes about 2 CPU cores.

## Layouts

| Layout | Shows |
|---|---|
| `all` | `camera_main` large on top, `camera_left` and `camera_right` below |
| `head` | `camera_main` only |
| `wrists` | `camera_left` and `camera_right` side by side |

```bash
$ curl -X POST "http://<this computer>:8091/layout?name=head"
```

Every open page switches within 2 s.
The choice is saved in the `layout` file next to the script (`--layout-file`), so a restart keeps it.
Only the cameras the layout shows are turned into JPEG pictures for the page.
