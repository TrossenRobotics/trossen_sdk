#!/usr/bin/env python3
"""Live camera view for a TV, fed by a recorder's `video_forward` stream.

Connects to the recorder's forward port, decodes the encoded camera video, and serves a 16:9
page (first camera large on top, the others below) plus one MJPEG stream per camera, so any
browser on the network shows the view.

Three layouts: "all" (head camera large, both wrist cameras below), "head" and "wrists" (left and
right side by side). POST /layout?name=<layout> switches every open page; the choice is kept in
--layout-file across restarts.

Usage:
    python3 live_view_receiver.py --rig rivet-01.local --rig-port 8092 --port 8091

Use the rig's .local name: it routes over the LAN. The bare tailnet name sends the video
through the rig's tailscaled, which costs the rig CPU time.
"""
import argparse
import html
import io
import json
import queue
import socket
import struct
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

import av
from PIL import Image

MAGIC = b"TRLV"
WIRE_VERSION = 1
HEADER = struct.Struct("<BBHqI")  # stream index, flags, reserved, capture time ns, length
FLAG_KEYFRAME = 0x01
NO_DATA_TIMEOUT_S = 2.0
RETRY_S = 1.0
CODECS = {"h264": "h264", "h265": "hevc"}
# Packets a stream's decoder may fall behind by before the receiver skips to the next keyframe.
MAX_PENDING_PACKETS = 8
# Layout name -> (camera id, JPEG width) per tile, in page order.
LAYOUTS = {
    "all": (("camera_main", 1152), ("camera_left", 576), ("camera_right", 576)),
    "head": (("camera_main", 1920),),
    "wrists": (("camera_left", 960), ("camera_right", 960)),
}
DEFAULT_LAYOUT = "all"


class Views:
    """Latest decoded picture and latest JPEG per camera, shared by the reader and the server."""

    def __init__(self):
        self.lock = threading.Condition()
        self.ids = []
        self.frames = {}  # index -> av.VideoFrame, newest decoded
        self.jpegs = {}  # index -> (sequence, bytes)
        self.connected = False
        self.last_data = 0.0
        self.layout = DEFAULT_LAYOUT

    def alive(self):
        with self.lock:
            return self.connected and time.monotonic() - self.last_data < NO_DATA_TIMEOUT_S


def recv_exact(sock, n):
    buf = bytearray()
    while len(buf) < n:
        chunk = sock.recv(n - len(buf))
        if not chunk:
            raise ConnectionError("recorder closed the connection")
        buf += chunk
    return bytes(buf)


def decode_loop(codec, index, packets, views):
    """Decode one stream's packets in order; one thread per stream keeps decoding parallel."""
    ctx = av.CodecContext.create(codec, "r")
    while True:
        data = packets.get()
        if data is None:
            return
        try:
            frames = ctx.decode(av.Packet(data))
        except av.error.FFmpegError:
            continue
        if frames:
            with views.lock:
                views.frames[index] = frames[-1]


def read_stream(sock, views):
    """Read the hello, then hand packets to one decoder thread per stream until the connection ends."""
    head = recv_exact(sock, 5)
    if head[:4] != MAGIC or head[4] != WIRE_VERSION:
        raise ConnectionError(f"not a video_forward v{WIRE_VERSION} stream: {head!r}")
    line = bytearray()
    while not line.endswith(b"\n"):
        line += recv_exact(sock, 1)
    hello = json.loads(line)
    codec = CODECS[hello["codec"]]
    queues = [queue.Queue() for _ in hello["streams"]]
    waiting = [False] * len(queues)
    threads = [threading.Thread(target=decode_loop, args=(codec, i, q, views), daemon=True)
               for i, q in enumerate(queues)]
    for t in threads:
        t.start()
    with views.lock:
        views.ids = hello["streams"]
        views.frames.clear()
        views.connected = True
        views.last_data = time.monotonic()
    print(f"connected: {hello['codec']} {', '.join(hello['streams'])}", flush=True)
    try:
        while True:
            index, flags, _reserved, _ts, length = HEADER.unpack(recv_exact(sock, HEADER.size))
            data = recv_exact(sock, length)
            with views.lock:
                views.last_data = time.monotonic()
            # A decoder that falls behind skips to the next keyframe, which decodes on its own.
            q = queues[index]
            if flags & FLAG_KEYFRAME:
                if waiting[index] or q.qsize() >= MAX_PENDING_PACKETS:
                    while not q.empty():
                        q.get_nowait()
                waiting[index] = False
            elif waiting[index]:
                continue
            elif q.qsize() >= MAX_PENDING_PACKETS:
                waiting[index] = True
                continue
            q.put(data)
    finally:
        for q in queues:
            q.put(None)


def reader(rig, rig_port, views):
    while True:
        try:
            with socket.create_connection((rig, rig_port), timeout=NO_DATA_TIMEOUT_S) as sock:
                sock.settimeout(NO_DATA_TIMEOUT_S)
                read_stream(sock, views)
        except (OSError, ConnectionError, ValueError, KeyError, av.error.FFmpegError) as e:
            with views.lock:
                was = views.connected
                views.connected = False
            if was:
                print(f"disconnected: {e}", flush=True)
        time.sleep(RETRY_S)


def encoder(views, fps, quality):
    """Turn the newest picture of each camera the layout shows into a JPEG, fps times a second."""
    period = 1.0 / fps
    seq = 0
    while True:
        start = time.monotonic()
        with views.lock:
            frames = dict(views.frames)
            views.frames.clear()
            widths = dict(LAYOUTS[views.layout])
            ids = list(views.ids)
        for index, frame in frames.items():
            width = widths.get(ids[index]) if index < len(ids) else None
            if width is None:
                continue
            height = round(frame.height * width / frame.width) // 2 * 2
            image = frame.reformat(width=width, height=height, format="rgb24").to_image()
            buf = io.BytesIO()
            image.save(buf, "JPEG", quality=quality)
            seq += 1
            with views.lock:
                views.jpegs[index] = (seq, buf.getvalue())
                views.lock.notify_all()
        time.sleep(max(0.0, period - (time.monotonic() - start)))


def build_page(ids):
    tiles = "".join(
        f'<div class="tile" data-id="{html.escape(s)}"><img data-i="{i}" alt=""><div class="wait">waiting for '
        f'{html.escape(s)}</div><span class="label">{html.escape(s)}</span></div>\n'
        for i, s in enumerate(ids))
    shown = json.dumps({name: [cam for cam, _ in tiles_] for name, tiles_ in LAYOUTS.items()})
    return f"""<!DOCTYPE html>
<html><head><meta charset="utf-8">
<title>Rivet camera view</title>
<style>
html,body{{margin:0;height:100%;background:#000;color:#bbb;font:16px sans-serif;overflow:hidden}}
#page{{width:min(100vw,177.78vh);aspect-ratio:16/9;margin:0 auto;display:flex;justify-content:center}}
#views{{height:100%;display:grid;gap:4px}}
#views.all{{aspect-ratio:16/15;grid-template-rows:2fr 1fr;grid-template-columns:1fr 1fr}}
#views.all>.tile[data-id="camera_main"]{{grid-column:1/-1}}
#views.head{{width:100%;grid-template:1fr/1fr}}
#views.wrists{{width:100%;grid-template:1fr/1fr 1fr}}
.tile{{position:relative;min-width:0;min-height:0;background:#111}}
.tile.off{{display:none}}
.tile img{{display:block;width:100%;height:100%;object-fit:contain}}
.label{{position:absolute;left:6px;top:4px;padding:1px 6px;background:rgba(0,0,0,.55);border-radius:4px;font-size:14px}}
.wait{{position:absolute;inset:0;display:flex;align-items:center;justify-content:center}}
</style></head><body><div id="page"><div id="views">
{tiles}</div></div><script>
const SHOWN = {shown};
const views = document.getElementById('views');
const imgs = [...document.querySelectorAll('img[data-i]')];
const visible = (img) => !img.parentElement.classList.contains('off');
const connect = (img) => {{ img.src = '/stream/' + img.dataset.i + '?t=' + Date.now(); }};
const setWaiting = (on) => {{ for (const img of imgs) img.nextElementSibling.style.display = on ? '' : 'none'; }};
let down = false, layout = '';
for (const img of imgs) img.onload = () => {{ if (!down) img.nextElementSibling.style.display = 'none'; }};
const applyLayout = (name) => {{
  layout = name;
  views.className = name;
  for (const img of imgs) {{
    const on = SHOWN[name].includes(img.parentElement.dataset.id);
    img.parentElement.classList.toggle('off', !on);
    if (on) connect(img); else img.removeAttribute('src');
  }}
}};
const poll = async () => {{
  try {{
    const r = await fetch('/state', {{cache: 'no-store', signal: AbortSignal.timeout(1500)}});
    const st = await r.json();
    if (st.layout !== layout) applyLayout(st.layout);
    if (!st.alive) throw new Error();
    if (down) {{ down = false; imgs.filter(visible).forEach(connect); }}
  }} catch (e) {{ if (!down) {{ down = true; setWaiting(true); }} }}
}};
poll();
setInterval(poll, 2000);
</script></body></html>
"""


def make_handler(views, ids, layout_file):
    page = build_page(ids).encode()

    class Handler(BaseHTTPRequestHandler):
        def log_message(self, *args):
            pass

        def reply(self, code, body=b"", content_type="text/plain; charset=utf-8"):
            self.send_response(code)
            self.send_header("Content-Type", content_type)
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Cache-Control", "no-store")
            self.end_headers()
            self.wfile.write(body)

        def do_GET(self):
            path = self.path.split("?")[0]
            if path == "/":
                self.reply(200, page, "text/html; charset=utf-8")
            elif path == "/state":
                with views.lock:
                    layout = views.layout
                body = json.dumps({"alive": views.alive(), "layout": layout}).encode()
                self.reply(200, body, "application/json")
            elif path.startswith("/stream/") and path[8:].isdigit() and int(path[8:]) < len(ids):
                self.stream(int(path[8:]))
            else:
                self.send_error(404)

        def do_POST(self):
            path, _, query = self.path.partition("?")
            if path != "/layout":
                self.send_error(404)
                return
            name = dict(p.partition("=")[::2] for p in query.split("&") if p).get("name", "")
            if name not in LAYOUTS:
                self.reply(400, f"unknown layout '{name}'; use one of {', '.join(LAYOUTS)}\n".encode())
                return
            with views.lock:
                views.layout = name
            try:
                layout_file.write_text(name + "\n")
            except OSError as e:
                print(f"could not save the layout to {layout_file}: {e}", flush=True)
            print(f"layout: {name}", flush=True)
            self.reply(204)

        def stream(self, index):
            self.send_response(200)
            self.send_header("Content-Type", "multipart/x-mixed-replace; boundary=frame")
            self.send_header("Cache-Control", "no-store")
            self.end_headers()
            last = 0
            try:
                while True:
                    with views.lock:
                        views.lock.wait_for(
                            lambda: views.jpegs.get(index, (0, b""))[0] != last, timeout=5)
                        seq, jpeg = views.jpegs.get(index, (0, b""))
                    if seq == last:
                        continue
                    last = seq
                    self.wfile.write(b"--frame\r\nContent-Type: image/jpeg\r\nContent-Length: "
                                     + str(len(jpeg)).encode() + b"\r\n\r\n" + jpeg + b"\r\n")
            except (BrokenPipeError, ConnectionResetError):
                pass

    return Handler


def main():
    p = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    p.add_argument("--rig", required=True, help="recorder host, e.g. rivet-01.local")
    p.add_argument("--rig-port", type=int, default=8092, help="recorder video_forward port")
    p.add_argument("--port", type=int, default=8091, help="port this page is served on")
    p.add_argument("--streams", default="camera_main,camera_left,camera_right",
                   help="camera ids in tile order, matching the recorder's video_forward streams")
    p.add_argument("--fps", type=float, default=15.0, help="JPEG updates per second per tile")
    p.add_argument("--quality", type=int, default=70, help="JPEG quality, 1 to 95")
    p.add_argument("--layout-file", type=Path, default=Path(__file__).with_name("layout"),
                   help="file that keeps the chosen layout across restarts")
    args = p.parse_args()
    ids = args.streams.split(",")

    views = Views()
    try:
        saved = args.layout_file.read_text().strip()
    except OSError:
        saved = DEFAULT_LAYOUT
    views.layout = saved if saved in LAYOUTS else DEFAULT_LAYOUT
    threading.Thread(target=reader, args=(args.rig, args.rig_port, views), daemon=True).start()
    threading.Thread(target=encoder, args=(views, args.fps, args.quality), daemon=True).start()
    server = ThreadingHTTPServer(("0.0.0.0", args.port), make_handler(views, ids, args.layout_file))
    server.daemon_threads = True
    print(f"camera view at http://{socket.gethostname()}:{args.port}/ (layout {views.layout})", flush=True)
    server.serve_forever()


if __name__ == "__main__":
    main()
