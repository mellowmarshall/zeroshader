#!/usr/bin/env python3
"""ZeroShader MCP Server (zero-dependency Python stdlib JSON-RPC 2.0 over stdio).

Exposes live H.264 decoder ASIC camera telemetry (face count, bounding boxes, motion %,
presence transitions) and on-demand video inspection to any MCP-compatible AI client
(Claude Desktop, Cursor, T3 Code, etc.).
"""

import glob
import json
import os
import platform
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path
from typing import Any

SERVER_NAME = "zeroshader"
SERVER_VERSION = "0.2.0"
PROTOCOL_VERSION = "2024-11-05"


def default_state_file() -> str:
    env_p = os.environ.get("ZEROSHADER_STATE_FILE")
    if env_p:
        return env_p
    return str(Path(tempfile.gettempdir()) / "zeroshader_state.json")


def find_zeroshader_bin() -> str | None:
    env_bin = os.environ.get("ZEROSHADER_BIN")
    if env_bin and os.path.isfile(env_bin):
        return env_bin
    found = shutil.which("zeroshader")
    if found:
        return found
    for cand in (
        Path.home() / ".local" / "bin" / "zeroshader",
        Path("/usr/local/bin/zeroshader"),
    ):
        if cand.is_file():
            return str(cand)
    return None


def read_live_state(state_file: str) -> dict[str, Any]:
    p = Path(state_file)
    if not p.is_file():
        return {
            "active": False,
            "state_file": state_file,
            "error": "State file not found. Start zeroshader (--state-file) or enable the ZeroShader OBS plugin.",
        }
    try:
        data = json.loads(p.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as exc:
        return {"active": False, "state_file": state_file, "error": f"Unreadable state file: {exc}"}

    ts_ms = int(data.get("ts_ms", 0))
    now_ms = int(time.time() * 1000)
    age_sec = round(max(0.0, (now_ms - ts_ms) / 1000.0), 3) if ts_ms > 0 else None
    face_count = int(data.get("face_count", len(data.get("faces", []))))
    return {
        "active": age_sec is None or age_sec < 5.0,
        "state_file": state_file,
        "age_sec": age_sec,
        "present": face_count > 0,
        "face_count": face_count,
        "faces": data.get("faces", []),
        "motion_pct": data.get("motion_pct", 0.0),
        "backend": data.get("backend", "unknown"),
        "dec_ms": data.get("dec_ms", 0.0),
        "frame": data.get("frame", 0),
        "width": data.get("w", 0),
        "height": data.get("h", 0),
    }


def tool_get_camera_state(args: dict[str, Any]) -> dict[str, Any]:
    state_file = str(args.get("state_file") or default_state_file())
    return read_live_state(state_file)


def tool_wait_for_presence_change(args: dict[str, Any]) -> dict[str, Any]:
    target = bool(args.get("target_present", True))
    timeout_sec = max(0.5, min(60.0, float(args.get("timeout_sec", 15.0))))
    state_file = str(args.get("state_file") or default_state_file())
    deadline = time.monotonic() + timeout_sec
    last = read_live_state(state_file)
    while time.monotonic() < deadline:
        last = read_live_state(state_file)
        if last.get("active") and bool(last.get("present")) == target:
            return {"matched": True, "state": last}
        time.sleep(0.1)
    return {"matched": False, "timeout_sec": timeout_sec, "state": last}


def tool_inspect_video(args: dict[str, Any]) -> dict[str, Any]:
    input_path = str(args.get("input_path", "")).strip()
    if not input_path:
        raise ValueError("input_path is required")
    if not os.path.exists(input_path):
        raise ValueError(f"Input file does not exist: {input_path}")
    bin_path = find_zeroshader_bin()
    if not bin_path:
        raise RuntimeError("zeroshader binary not found in PATH or ZEROSHADER_BIN")

    mode = str(args.get("mode", "face"))
    if mode not in ("face", "motion", "both"):
        raise ValueError("mode must be one of: face, motion, both")
    max_frames = max(1, min(120, int(args.get("max_frames", 15))))
    backend = str(args.get("backend", "auto"))

    with tempfile.NamedTemporaryFile(prefix="zeroshader_mcp_", suffix=".jsonl", delete=False) as tf:
        jsonl_path = tf.name
    try:
        cmd = [
            bin_path,
            "--input", input_path,
            "--mode", mode,
            "--effect", "none",
            "--backend", backend,
            "--max-frames", str(max_frames),
            "--json-out", jsonl_path,
        ]
        res = subprocess.run(cmd, capture_output=True, text=True, timeout=60, check=False)
        if res.returncode != 0:
            raise RuntimeError(f"zeroshader exited {res.returncode}: {(res.stderr or res.stdout).strip()}")

        frames = []
        with open(jsonl_path, "r", encoding="utf-8") as f:
            for line in f:
                line = line.strip()
                if line:
                    frames.append(json.loads(line))

        face_counts = [int(fr.get("face_count", 0)) for fr in frames]
        motions = [float(fr.get("motion_pct", 0.0)) for fr in frames]
        return {
            "input_path": input_path,
            "mode": mode,
            "backend": frames[0].get("backend", backend) if frames else backend,
            "frames_analyzed": len(frames),
            "frames_with_faces": sum(1 for c in face_counts if c > 0),
            "max_faces": max(face_counts) if face_counts else 0,
            "mean_motion_pct": round(sum(motions) / len(motions), 4) if motions else 0.0,
            "sample_frames": frames[:5],
        }
    finally:
        try:
            os.unlink(jsonl_path)
        except OSError:
            pass


def tool_get_environment_status(_args: dict[str, Any]) -> dict[str, Any]:
    sys_name = platform.system()
    v4l2_devices = []
    if sys_name == "Linux":
        for dev in sorted(glob.glob("/dev/video*")):
            name_file = Path("/sys/class/video4linux") / Path(dev).name / "name"
            label = name_file.read_text(encoding="utf-8").strip() if name_file.is_file() else ""
            v4l2_devices.append({"device": dev, "label": label})

    obs_candidates = {
        "Linux": [
            Path.home() / ".config" / "obs-studio" / "plugins" / "obs-zeroshader",
            Path.home() / ".var" / "app" / "com.obsproject.Studio" / "config" / "obs-studio" / "plugins" / "obs-zeroshader",
            Path("/usr/lib/x86_64-linux-gnu/obs-plugins/obs-zeroshader.so"),
            Path("/usr/lib/aarch64-linux-gnu/obs-plugins/obs-zeroshader.so"),
            Path("/usr/lib64/obs-plugins/obs-zeroshader.so"),
            Path("/usr/lib/obs-plugins/obs-zeroshader.so"),
        ],
        "Darwin": [
            Path.home() / "Library" / "Application Support" / "obs-studio" / "plugins" / "obs-zeroshader.plugin",
        ],
        "Windows": [
            Path(os.environ.get("PROGRAMDATA") or r"C:\ProgramData") / "obs-studio" / "plugins" / "obs-zeroshader",
        ],
    }
    candidates = obs_candidates.get(sys_name, [])
    found_obs = next((p for p in candidates if p.exists()), None)
    obs_plugin_dir = found_obs or (candidates[0] if candidates else None)
    return {
        "os": sys_name,
        "arch": platform.machine(),
        "zeroshader_bin": find_zeroshader_bin(),
        "default_state_file": default_state_file(),
        "obs_plugin_dir": str(obs_plugin_dir) if obs_plugin_dir else None,
        "obs_plugin_installed": found_obs is not None,
        "v4l2_devices": v4l2_devices,
    }


TOOLS: list[dict[str, Any]] = [
    {
        "name": "get_camera_state",
        "description": "Read live face detections, bounding boxes, presence, and motion % from ZeroShader (OBS plugin or standalone virtual cam).",
        "inputSchema": {
            "type": "object",
            "properties": {
                "state_file": {"type": "string", "description": "Optional override path to zeroshader_state.json"},
            },
        },
    },
    {
        "name": "wait_for_presence_change",
        "description": "Wait (bounded up to 60s) until a person appears on or leaves the ZeroShader camera feed.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "target_present": {"type": "boolean", "description": "True to wait for face present, false to wait for absent"},
                "timeout_sec": {"type": "number", "description": "Max seconds to wait (0.5..60, default 15)"},
                "state_file": {"type": "string", "description": "Optional override path to zeroshader_state.json"},
            },
            "required": ["target_present"],
        },
    },
    {
        "name": "inspect_video",
        "description": "Run ZeroShader H.264 decoder ASIC vision directly on a local video file and return face boxes, motion %, and decode latency.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "input_path": {"type": "string", "description": "Path to video file"},
                "mode": {"type": "string", "enum": ["face", "motion", "both"], "description": "Model mode (default: face)"},
                "max_frames": {"type": "integer", "description": "Frames to analyze (1..120, default 15)"},
                "backend": {"type": "string", "description": "Decoder backend (default: auto)"},
            },
            "required": ["input_path"],
        },
    },
    {
        "name": "get_environment_status",
        "description": "Check installed ZeroShader binary, OBS plugin directory, default state file, and Linux V4L2 camera devices.",
        "inputSchema": {"type": "object", "properties": {}},
    },
]

TOOL_HANDLERS = {
    "get_camera_state": tool_get_camera_state,
    "wait_for_presence_change": tool_wait_for_presence_change,
    "inspect_video": tool_inspect_video,
    "get_environment_status": tool_get_environment_status,
}


def send_msg(msg: dict[str, Any]) -> None:
    sys.stdout.write(json.dumps(msg, separators=(",", ":")) + "\n")
    sys.stdout.flush()


def handle_request(req: dict[str, Any]) -> None:
    method = req.get("method", "")
    req_id = req.get("id")
    params = req.get("params") or {}

    if method == "notifications/initialized" or req_id is None:
        return

    if method == "initialize":
        send_msg({
            "jsonrpc": "2.0",
            "id": req_id,
            "result": {
                "protocolVersion": PROTOCOL_VERSION,
                "capabilities": {"tools": {}},
                "serverInfo": {"name": SERVER_NAME, "version": SERVER_VERSION},
            },
        })
        return

    if method == "ping":
        send_msg({"jsonrpc": "2.0", "id": req_id, "result": {}})
        return

    if method == "tools/list":
        send_msg({"jsonrpc": "2.0", "id": req_id, "result": {"tools": TOOLS}})
        return

    if method == "tools/call":
        name = params.get("name", "")
        arguments = params.get("arguments") or {}
        handler = TOOL_HANDLERS.get(name)
        if not handler:
            send_msg({
                "jsonrpc": "2.0",
                "id": req_id,
                "error": {"code": -32601, "message": f"Unknown tool: {name}"},
            })
            return
        try:
            result = handler(arguments)
            send_msg({
                "jsonrpc": "2.0",
                "id": req_id,
                "result": {
                    "content": [{"type": "text", "text": json.dumps(result, indent=2)}],
                    "isError": False,
                },
            })
        except Exception as exc:
            send_msg({
                "jsonrpc": "2.0",
                "id": req_id,
                "result": {
                    "content": [{"type": "text", "text": f"Error: {exc}"}],
                    "isError": True,
                },
            })
        return

    send_msg({
        "jsonrpc": "2.0",
        "id": req_id,
        "error": {"code": -32601, "message": f"Method not found: {method}"},
    })


def main() -> int:
    for line in sys.stdin:
        line = line.strip()
        if not line:
            continue
        try:
            req = json.loads(line)
        except json.JSONDecodeError as exc:
            send_msg({"jsonrpc": "2.0", "id": None, "error": {"code": -32700, "message": str(exc)}})
            continue
        handle_request(req)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
