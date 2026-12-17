#!/usr/bin/env python3
"""OBS WebSocket v5 Bridge for ZeroShader.

Consumes live NDJSON telemetry from zeroshader's Unix domain socket and drives OBS Studio:
  - Smooth Center-Stage Auto-Frame (SetSceneItemTransform crop + scale)
  - Auto-BRB Presence Scene Switching (SetCurrentProgramScene with hysteresis)
  - Atomic JSON state file for zeroshader-mcp consumers
"""

import argparse
import asyncio
import base64
import hashlib
import json
import os
import signal
import sys
import tempfile
import time
import uuid
from pathlib import Path
from typing import Any

import websockets


def obs_auth_string(password: str, salt: str, challenge: str) -> str:
    secret = base64.b64encode(hashlib.sha256((password + salt).encode("utf-8")).digest()).decode("ascii")
    return base64.b64encode(hashlib.sha256((secret + challenge).encode("utf-8")).digest()).decode("ascii")


class SmoothAutoFrameController:
    def __init__(self, source_w: int, source_h: int, canvas_w: int, canvas_h: int, alpha: float = 0.14):
        self.sw = max(2, source_w)
        self.sh = max(2, source_h)
        self.cw = max(2, canvas_w)
        self.ch = max(2, canvas_h)
        self.alpha = alpha
        self.cx = 0.5
        self.cy = 0.5
        self.zoom = 1.0
        self.last_crop: tuple[int, int, int, int] | None = None

    def update(self, faces: list[dict[str, Any]]) -> dict[str, Any] | None:
        if faces:
            x0 = min(f["x"] for f in faces)
            y0 = min(f["y"] for f in faces)
            x1 = max(f["x"] + f["w"] for f in faces)
            y1 = max(f["y"] + f["h"] for f in faces)
            tx = 0.5 * (x0 + x1)
            ty = max(0.0, min(1.0, 0.5 * (y0 + y1) + 0.04))
            span = max(x1 - x0, y1 - y0, 0.22)
            tz = max(1.0, min(1.9, 0.52 / span))
        else:
            tx, ty, tz = 0.5, 0.5, 1.0

        a = self.alpha
        self.cx = (1.0 - a) * self.cx + a * tx
        self.cy = (1.0 - a) * self.cy + a * ty
        self.zoom = (1.0 - a) * self.zoom + a * tz

        half_w = 0.5 / self.zoom
        half_h = 0.5 / self.zoom
        cx = max(half_w, min(1.0 - half_w, self.cx))
        cy = max(half_h, min(1.0 - half_h, self.cy))

        left = int(round((cx - half_w) * self.sw))
        top = int(round((cy - half_h) * self.sh))
        right = int(round((1.0 - (cx + half_w)) * self.sw))
        bottom = int(round((1.0 - (cy + half_h)) * self.sh))
        crop = (max(0, left), max(0, top), max(0, right), max(0, bottom))

        if self.last_crop is not None and max(abs(a_ - b_) for a_, b_ in zip(crop, self.last_crop)) < 2:
            return None
        self.last_crop = crop

        vis_w = max(1, self.sw - crop[0] - crop[2])
        vis_h = max(1, self.sh - crop[1] - crop[3])
        return {
            "cropLeft": crop[0],
            "cropTop": crop[1],
            "cropRight": crop[2],
            "cropBottom": crop[3],
            "scaleX": round(self.cw / vis_w, 4),
            "scaleY": round(self.ch / vis_h, 4),
            "positionX": 0.0,
            "positionY": 0.0,
        }


class PresenceTracker:
    def __init__(self, active_scene: str, brb_scene: str, away_sec: float, return_sec: float):
        self.active_scene = active_scene
        self.brb_scene = brb_scene
        self.away_sec = away_sec
        self.return_sec = return_sec
        self.enabled = bool(active_scene and brb_scene)
        self.state = "active"
        self.absent_since: float | None = None
        self.present_since: float | None = None

    def update(self, face_count: int, now: float) -> str | None:
        if not self.enabled:
            return None
        if face_count > 0:
            self.absent_since = None
            if self.state == "brb":
                if self.present_since is None:
                    self.present_since = now
                elif now - self.present_since >= self.return_sec:
                    self.state = "active"
                    self.present_since = None
                    return self.active_scene
        else:
            self.present_since = None
            if self.state == "active":
                if self.absent_since is None:
                    self.absent_since = now
                elif now - self.absent_since >= self.away_sec:
                    self.state = "brb"
                    self.absent_since = None
                    return self.brb_scene
        return None


class ObsV5Client:
    def __init__(self, url: str, password: str):
        self.url = url
        self.password = password
        self.ws: Any = None
        self.connected = False

    async def connect(self) -> None:
        self.ws = await websockets.connect(self.url, open_timeout=5.0, close_timeout=2.0)
        hello = json.loads(await asyncio.wait_for(self.ws.recv(), timeout=5.0))
        if hello.get("op") != 0:
            raise RuntimeError(f"Expected OBS Hello (op 0), got: {hello}")
        identify_d: dict[str, Any] = {"rpcVersion": 1, "eventSubscriptions": 0}
        auth = hello.get("d", {}).get("authentication")
        if auth:
            identify_d["authentication"] = obs_auth_string(self.password, auth["salt"], auth["challenge"])
        await self.ws.send(json.dumps({"op": 1, "d": identify_d}))
        identified = json.loads(await asyncio.wait_for(self.ws.recv(), timeout=5.0))
        if identified.get("op") != 2:
            raise RuntimeError(f"OBS Identify rejected: {identified}")
        self.connected = True

    async def request(self, req_type: str, req_data: dict[str, Any]) -> dict[str, Any]:
        if not self.ws or not self.connected:
            raise RuntimeError("OBS WebSocket not connected")
        req_id = uuid.uuid4().hex[:12]
        await self.ws.send(json.dumps({
            "op": 6,
            "d": {"requestType": req_type, "requestId": req_id, "requestData": req_data},
        }))
        while True:
            msg = json.loads(await asyncio.wait_for(self.ws.recv(), timeout=5.0))
            if msg.get("op") == 7 and msg.get("d", {}).get("requestId") == req_id:
                d = msg["d"]
                if not d.get("requestStatus", {}).get("result", False):
                    raise RuntimeError(f"OBS {req_type} failed: {d.get('requestStatus')}")
                return d.get("responseData", {})

    async def close(self) -> None:
        self.connected = False
        if self.ws:
            await self.ws.close()
            self.ws = None


def write_state_atomic(path: str, payload: dict[str, Any]) -> None:
    tmp = f"{path}.tmp.{os.getpid()}"
    with open(tmp, "w", encoding="utf-8") as f:
        json.dump(payload, f, separators=(",", ":"))
    os.replace(tmp, path)


async def run_bridge(args: argparse.Namespace) -> int:
    stop_ev = asyncio.Event()
    loop = asyncio.get_running_loop()
    for sig in (signal.SIGINT, signal.SIGTERM):
        try:
            loop.add_signal_handler(sig, stop_ev.set)
        except NotImplementedError:
            pass

    obs: ObsV5Client | None = None
    scene_item_id: int | None = None
    if args.obs_url:
        obs = ObsV5Client(args.obs_url, args.obs_password)
        await obs.connect()
        print(f"[obs] authenticated -> {args.obs_url}", flush=True)
        if args.autoframe and args.scene and args.source:
            resp = await obs.request("GetSceneItemId", {"sceneName": args.scene, "sourceName": args.source})
            scene_item_id = int(resp["sceneItemId"])
            print(f"[obs] bound autoframe item scene={args.scene!r} source={args.source!r} id={scene_item_id}", flush=True)

    framer: SmoothAutoFrameController | None = None
    presence = PresenceTracker(args.active_scene, args.brb_scene, args.away_sec, args.return_sec)
    min_obs_interval = 1.0 / max(1.0, args.max_obs_hz)
    last_obs_send = 0.0
    frames_seen = 0
    obs_transforms_sent = 0
    obs_scene_switches = 0

    try:
        while not stop_ev.is_set():
            if args.max_frames > 0 and frames_seen >= args.max_frames:
                break
            try:
                reader, writer = await asyncio.open_unix_connection(args.sock)
            except (FileNotFoundError, ConnectionRefusedError):
                if not args.reconnect:
                    raise
                await asyncio.sleep(0.2)
                continue
            print(f"[sock] connected -> {args.sock}", flush=True)
            try:
                while not stop_ev.is_set():
                    if args.max_frames > 0 and frames_seen >= args.max_frames:
                        break
                    try:
                        raw = await asyncio.wait_for(reader.readline(), timeout=0.5)
                    except asyncio.TimeoutError:
                        continue
                    if not raw:
                        break
                    msg = json.loads(raw.decode("utf-8"))
                    frames_seen += 1
                    now = time.monotonic()

                    if framer is None and args.autoframe:
                        sw = args.source_w or int(msg.get("w", 768))
                        sh = args.source_h or int(msg.get("h", 432))
                        framer = SmoothAutoFrameController(sw, sh, args.canvas_w, args.canvas_h)

                    faces = msg.get("faces", [])
                    face_count = int(msg.get("face_count", len(faces)))
                    transform = None

                    if obs and framer and scene_item_id is not None and (now - last_obs_send) >= min_obs_interval:
                        transform = framer.update(faces)
                        if transform is not None:
                            await obs.request("SetSceneItemTransform", {
                                "sceneName": args.scene,
                                "sceneItemId": scene_item_id,
                                "sceneItemTransform": transform,
                            })
                            obs_transforms_sent += 1
                            last_obs_send = now

                    target_scene = presence.update(face_count, now)
                    if obs and target_scene:
                        await obs.request("SetCurrentProgramScene", {"sceneName": target_scene})
                        obs_scene_switches += 1
                        print(f"[obs] presence switch -> {target_scene!r} (faces={face_count})", flush=True)

                    if args.state_file:
                        write_state_atomic(args.state_file, {
                            "frame": msg.get("frame", frames_seen),
                            "ts_ms": msg.get("ts_ms", int(time.time() * 1000)),
                            "w": msg.get("w", 0),
                            "h": msg.get("h", 0),
                            "backend": msg.get("backend", "unknown"),
                            "dec_ms": msg.get("dec_ms", 0.0),
                            "motion_pct": msg.get("motion_pct", 0.0),
                            "face_count": face_count,
                            "faces": faces,
                            "presence": presence.state,
                            "last_transform": transform,
                        })
            finally:
                writer.close()
                await writer.wait_closed()
            if not args.reconnect:
                break
            await asyncio.sleep(0.2)
    finally:
        if obs:
            await obs.close()

    print(
        f"[bridge] done | frames={frames_seen} | transforms_sent={obs_transforms_sent} | scene_switches={obs_scene_switches}",
        flush=True,
    )
    return 0


def parse_args() -> argparse.Namespace:
    default_state = str(Path(tempfile.gettempdir()) / "zeroshader_state.json")
    p = argparse.ArgumentParser(description="OBS WebSocket v5 + MCP state bridge for ZeroShader")
    p.add_argument("--sock", default="/tmp/zeroshader.sock", help="Unix NDJSON socket from zeroshader")
    p.add_argument("--obs-url", default="ws://127.0.0.1:4455", help="OBS WebSocket v5 URL (empty to disable)")
    p.add_argument("--obs-password", default=os.environ.get("OBS_WS_PASSWORD", ""), help="OBS WebSocket v5 password")
    p.add_argument("--autoframe", action="store_true", help="Enable smooth SetSceneItemTransform auto-framing")
    p.add_argument("--scene", default="Main", help="OBS scene containing the webcam source")
    p.add_argument("--source", default="ZeroShader Cam", help="OBS source name to auto-frame")
    p.add_argument("--source-w", type=int, default=0, help="Source width (0 = infer from socket)")
    p.add_argument("--source-h", type=int, default=0, help="Source height (0 = infer from socket)")
    p.add_argument("--canvas-w", type=int, default=1920, help="OBS canvas width")
    p.add_argument("--canvas-h", type=int, default=1080, help="OBS canvas height")
    p.add_argument("--max-obs-hz", type=float, default=15.0, help="Max OBS transform updates/sec")
    p.add_argument("--active-scene", default="", help="Scene when face is present (enables auto-BRB)")
    p.add_argument("--brb-scene", default="", help="Scene when face is absent (enables auto-BRB)")
    p.add_argument("--away-sec", type=float, default=3.0, help="Seconds with 0 faces before switching to BRB")
    p.add_argument("--return-sec", type=float, default=0.5, help="Seconds with >=1 face before returning")
    p.add_argument("--state-file", default=default_state, help="Atomic live JSON state snapshot")
    p.add_argument("--reconnect", action="store_true", help="Auto-reconnect if zeroshader restarts")
    p.add_argument("--max-frames", type=int, default=0, help="Stop after N frames (0 = run until SIGINT/EOF)")
    return p.parse_args()


def cli_main() -> int:
    return asyncio.run(run_bridge(parse_args()))


if __name__ == "__main__":
    sys.exit(cli_main())
