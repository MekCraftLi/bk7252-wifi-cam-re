#!/usr/bin/env python3
"""Live Wi-Fi camera preview for BK7252NL (zero external dependencies).

Runs a local HTTP MJPEG preview server (http://127.0.0.1:8080) backed by
RPC v1 CAM_CAPTURE frames from `rpc_client.py`, and opens the browser.

Usage on Windows:
  python firmware/tools/preview_cam.py --tcp 192.168.10.143:4242
  python firmware/tools/preview_cam.py --tcp 192.168.10.143:4242 --http-port 8080 --no-browser
"""
from __future__ import annotations

import argparse
from http import server
from pathlib import Path
import struct
import sys
import threading
import time
from types import SimpleNamespace
import urllib.parse
import webbrowser

SCRIPT_DIR = Path(__file__).resolve().parent
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))

import rpc_client as rc  # noqa: E402


HTML_PAGE = """<!DOCTYPE html>
<html lang="zh-CN">
<head>
<meta charset="utf-8">
<title>BK7252NL 实时预览</title>
<style>
  body { font-family: system-ui, -apple-system, sans-serif; background: #111; color: #eee; margin: 0; padding: 20px; display: flex; flex-direction: column; align-items: center; }
  h1 { font-size: 18px; font-weight: 600; margin: 0 0 12px; }
  .viewer { background: #000; border: 1px solid #333; border-radius: 8px; overflow: hidden; box-shadow: 0 8px 30px rgba(0,0,0,.6); }
  img { display: block; max-width: 92vw; height: auto; min-width: 320px; min-height: 240px; }
  .bar { margin-top: 12px; display: flex; flex-wrap: wrap; gap: 8px; align-items: center; justify-content: center; }
  button, a.btn { background: #262626; color: #eee; border: 1px solid #444; border-radius: 6px; padding: 6px 12px; font-size: 13px; cursor: pointer; text-decoration: none; }
  button:hover, a.btn:hover { background: #383838; }
  .stats { margin-top: 10px; font-family: ui-monospace, Consolas, monospace; font-size: 12px; color: #9ecbff; }
</style>
</head>
<body>
  <h1>BK7252NL Wi-Fi 摄像头实时预览</h1>
  <div class="viewer"><img src="/stream.mjpg" alt="camera stream"></div>
  <div class="bar">
    <a class="btn" href="/snapshot.jpg" download="snapshot.jpg">保存截图</a>
    <button onclick="act('/api/res?w=640&h=480')">640×480</button>
    <button onclick="act('/api/res?w=320&h=240')">320×240</button>
    <button onclick="togglePin(22)">蓝灯 LED</button>
    <button onclick="togglePin(7)">红外 IR</button>
    <button onclick="act('/api/reset')">复位总线</button>
  </div>
  <div class="stats" id="stats">连接中...</div>
<script>
const pinState = {22: 0, 7: 0};
async function act(url) {
  try { await fetch(url, {method: 'POST'}); } catch (e) {}
}
function togglePin(pin) {
  pinState[pin] = pinState[pin] ? 0 : 1;
  act(`/api/gpio?pin=${pin}&val=${pinState[pin]}`);
}
async function pollStats() {
  try {
    const r = await fetch('/api/stats');
    const s = await r.json();
    document.getElementById('stats').textContent =
      `状态: ${s.state} | 分辨率: ${s.w}×${s.h} | ${s.bytes} B | FPS: ${s.fps.toFixed(2)} | 帧数: ${s.frames} | 错误: ${s.errors} | CRC: ${s.crc_ok ? 'OK' : 'FAIL'}`;
  } catch (e) {
    document.getElementById('stats').textContent = '预览服务断开';
  }
}
setInterval(pollStats, 800);
pollStats();
</script>
</body>
</html>
"""


class CameraWorker:
    def __init__(self, tcp: str, key_hex: str | None) -> None:
        self.tcp = tcp
        self.key_hex = key_hex
        self.lock = threading.Lock()
        self.cond = threading.Condition(self.lock)
        self.cmd_lock = threading.Lock()
        self.stop_event = threading.Event()
        self.transport: rc.Transport | None = None

        self.latest_jpeg: bytes = b""
        self.frame_seq = 0
        self.stats = {
            "state": "connecting",
            "w": 0,
            "h": 0,
            "bytes": 0,
            "fps": 0.0,
            "frames": 0,
            "errors": 0,
            "crc_ok": False,
        }
        self._fps_ts = time.monotonic()
        self._fps_frames = 0

    def _ensure_connected(self) -> rc.Transport:
        if self.transport is None:
            args = SimpleNamespace(tcp=self.tcp, uart=None, baud=115200, key_hex=self.key_hex)
            t = rc.Transport(args)
            t.open()
            if self.key_hex:
                t.auth_handshake()
            self.transport = t
        return self.transport

    def _close_transport(self) -> None:
        if self.transport is not None:
            try:
                self.transport.close()
            except Exception:
                pass
            self.transport = None

    def set_res(self, w: int, h: int, q: int = 60) -> None:
        with self.cmd_lock:
            try:
                t = self._ensure_connected()
                t.call(rc.CMD_CAM_SET_PARAM, struct.pack("<HHH", w, h, q))
            except Exception:
                self._close_transport()

    def set_gpio(self, pin: int, val: int) -> None:
        with self.cmd_lock:
            try:
                t = self._ensure_connected()
                t.call(rc.CMD_GPIO_SET, bytes([pin & 0xFF, 1 if val else 0]))
            except Exception:
                self._close_transport()

    def bus_reset(self) -> None:
        with self.cmd_lock:
            try:
                t = self._ensure_connected()
                t.call(rc.CMD_CAM_BUS_RESET)
            except Exception:
                self._close_transport()

    def run(self) -> None:
        while not self.stop_event.is_set():
            try:
                with self.cmd_lock:
                    t = self._ensure_connected()
                    resp, data, evt = t.call(rc.CMD_CAM_CAPTURE, want_chunks=True, timeout=10.0)
                if resp is None or resp[0] != 0 or len(resp[1]) < 28 or not data:
                    with self.lock:
                        self.stats["errors"] += 1
                        self.stats["state"] = f"capture err 0x{resp[0] if resp else 0xFFFF:04x}"
                    time.sleep(0.2)
                    continue

                _, _, w, h, _, _, _ = struct.unpack_from("<7I", resp[1], 0)
                crc_ok = rc.check_transfer(resp, data, evt)
                if data[:2] != b"\xff\xd8":
                    with self.lock:
                        self.stats["errors"] += 1
                        self.stats["state"] = "bad SOI"
                    continue

                now = time.monotonic()
                with self.cond:
                    self.latest_jpeg = data
                    self.frame_seq += 1
                    self._fps_frames += 1
                    elapsed = now - self._fps_ts
                    if elapsed >= 1.0:
                        self.stats["fps"] = self._fps_frames / elapsed
                        self._fps_ts = now
                        self._fps_frames = 0
                    self.stats["state"] = "streaming"
                    self.stats["w"] = w
                    self.stats["h"] = h
                    self.stats["bytes"] = len(data)
                    self.stats["frames"] += 1
                    self.stats["crc_ok"] = crc_ok
                    self.cond.notify_all()
            except Exception as exc:
                self._close_transport()
                with self.lock:
                    self.stats["errors"] += 1
                    self.stats["state"] = f"reconnecting ({exc})"
                time.sleep(0.8)

    def stop(self) -> None:
        self.stop_event.set()
        with self.cond:
            self.cond.notify_all()
        with self.cmd_lock:
            self._close_transport()


def make_handler(worker: CameraWorker):
    class Handler(server.BaseHTTPRequestHandler):
        def log_message(self, format: str, *args) -> None:  # noqa: A002
            pass

        def do_GET(self) -> None:
            parsed = urllib.parse.urlparse(self.path)
            if parsed.path in ("/", "/index.html"):
                body = HTML_PAGE.encode("utf-8")
                self.send_response(200)
                self.send_header("Content-Type", "text/html; charset=utf-8")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)
            elif parsed.path == "/api/stats":
                import json
                with worker.lock:
                    body = json.dumps(worker.stats).encode("utf-8")
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Cache-Control", "no-store")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)
            elif parsed.path == "/snapshot.jpg":
                with worker.lock:
                    img = worker.latest_jpeg
                if not img:
                    self.send_error(503, "No frame yet")
                    return
                self.send_response(200)
                self.send_header("Content-Type", "image/jpeg")
                self.send_header("Cache-Control", "no-store")
                self.send_header("Content-Length", str(len(img)))
                self.end_headers()
                self.wfile.write(img)
            elif parsed.path == "/stream.mjpg":
                self.send_response(200)
                self.send_header("Content-Type", "multipart/x-mixed-replace; boundary=frame")
                self.send_header("Cache-Control", "no-store")
                self.end_headers()
                last_seq = -1
                try:
                    while not worker.stop_event.is_set():
                        with worker.cond:
                            worker.cond.wait_for(
                                lambda: worker.frame_seq != last_seq or worker.stop_event.is_set(),
                                timeout=2.0,
                            )
                            if worker.stop_event.is_set():
                                break
                            if worker.frame_seq == last_seq or not worker.latest_jpeg:
                                continue
                            img = worker.latest_jpeg
                            last_seq = worker.frame_seq
                        header = (
                            b"--frame\r\n"
                            b"Content-Type: image/jpeg\r\n"
                            + f"Content-Length: {len(img)}\r\n\r\n".encode("ascii")
                        )
                        self.wfile.write(header + img + b"\r\n")
                        self.wfile.flush()
                except (BrokenPipeError, ConnectionResetError, OSError):
                    pass
            else:
                self.send_error(404)

        def do_POST(self) -> None:
            parsed = urllib.parse.urlparse(self.path)
            qs = urllib.parse.parse_qs(parsed.query)
            if parsed.path == "/api/res":
                w = int(qs.get("w", ["640"])[0])
                h = int(qs.get("h", ["480"])[0])
                worker.set_res(w, h)
            elif parsed.path == "/api/gpio":
                pin = int(qs.get("pin", ["22"])[0])
                val = int(qs.get("val", ["0"])[0])
                worker.set_gpio(pin, val)
            elif parsed.path == "/api/reset":
                worker.bus_reset()
            else:
                self.send_error(404)
                return
            self.send_response(200)
            self.send_header("Content-Length", "2")
            self.end_headers()
            self.wfile.write(b"OK")

    return Handler


def main() -> int:
    ap = argparse.ArgumentParser(description="Live Wi-Fi camera preview via RPC v1")
    ap.add_argument("--tcp", default="192.168.10.143:4242", help="Camera host:port")
    ap.add_argument("--key-hex", default=None, help="Optional auth key hex")
    ap.add_argument("--http-port", type=int, default=8080, help="Local web preview port")
    ap.add_argument("--no-browser", action="store_true", help="Do not auto-open browser")
    args = ap.parse_args()

    worker = CameraWorker(args.tcp, args.key_hex)
    thread = threading.Thread(target=worker.run, daemon=True)
    thread.start()

    httpd = server.ThreadingHTTPServer(("127.0.0.1", args.http_port), make_handler(worker))
    url = f"http://127.0.0.1:{args.http_port}/"
    print(f"[+] BK7252NL live preview running at {url} (camera={args.tcp})")
    print("[*] Press Ctrl+C to stop.")
    if not args.no_browser:
        threading.Timer(0.6, lambda: webbrowser.open(url)).start()

    try:
        httpd.serve_forever()
    except KeyboardInterrupt:
        print("\n[*] Stopping...")
    finally:
        worker.stop()
        httpd.server_close()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
