#!/usr/bin/env python3
"""Real end-to-end integration test for zeroshader-mcp stdio server."""

import json
import os
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent


def rpc_call(proc: subprocess.Popen, payload: dict) -> dict:
    assert proc.stdin is not None and proc.stdout is not None
    proc.stdin.write(json.dumps(payload) + "\n")
    proc.stdin.flush()
    line = proc.stdout.readline()
    assert line, f"MCP server closed stdout unexpectedly (stderr={proc.stderr.read() if proc.stderr else ''})"
    return json.loads(line)


def main() -> int:
    env = os.environ.copy()
    env["PYTHONPATH"] = str(ROOT / "mcp") + (os.pathsep + env["PYTHONPATH"] if env.get("PYTHONPATH") else "")

    with tempfile.NamedTemporaryFile(prefix="zs_state_", suffix=".json", delete=False) as tf:
        state_path = tf.name
        tf.write(json.dumps({
            "frame": 7,
            "ts_ms": int(time.time() * 1000),
            "w": 768,
            "h": 432,
            "backend": "vulkan",
            "dec_ms": 39.4,
            "motion_pct": 0.12,
            "face_count": 2,
            "faces": [{"x": 0.2, "y": 0.2, "w": 0.2, "h": 0.25, "score": 0.81}],
        }).encode("utf-8"))

    proc = subprocess.Popen(
        [sys.executable, "-m", "zeroshader_mcp.server"],
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        env=env,
    )
    try:
        init = rpc_call(proc, {"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {}})
        assert init["result"]["serverInfo"]["name"] == "zeroshader", init

        listed = rpc_call(proc, {"jsonrpc": "2.0", "id": 2, "method": "tools/list", "params": {}})
        names = [t["name"] for t in listed["result"]["tools"]]
        assert "get_camera_state" in names and "inspect_video" in names, names

        status = rpc_call(proc, {
            "jsonrpc": "2.0", "id": 3, "method": "tools/call",
            "params": {"name": "get_environment_status", "arguments": {}},
        })
        status_obj = json.loads(status["result"]["content"][0]["text"])
        assert not status["result"]["isError"], status
        assert status_obj["os"] in ("Linux", "Darwin", "Windows"), status_obj

        cam = rpc_call(proc, {
            "jsonrpc": "2.0", "id": 4, "method": "tools/call",
            "params": {"name": "get_camera_state", "arguments": {"state_file": state_path}},
        })
        cam_obj = json.loads(cam["result"]["content"][0]["text"])
        assert cam_obj["active"] is True and cam_obj["present"] is True and cam_obj["face_count"] == 2, cam_obj

        wait_res = rpc_call(proc, {
            "jsonrpc": "2.0", "id": 5, "method": "tools/call",
            "params": {
                "name": "wait_for_presence_change",
                "arguments": {"target_present": True, "timeout_sec": 1.0, "state_file": state_path},
            },
        })
        wait_obj = json.loads(wait_res["result"]["content"][0]["text"])
        assert wait_obj["matched"] is True, wait_obj

        print(f"PASS: MCP stdio verified ({len(names)} tools, os={status_obj['os']}, bin={status_obj['zeroshader_bin']})")
        return 0
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=3)
        except subprocess.TimeoutExpired:
            proc.kill()
        try:
            os.unlink(state_path)
        except OSError:
            pass


if __name__ == "__main__":
    raise SystemExit(main())
