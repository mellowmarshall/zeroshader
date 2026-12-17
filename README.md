# ZeroShader

**Real-time computer vision running inside your GPU's H.264 video decoder ASIC — with 0% GPU shader compute.**

ZeroShader compiles neural networks into standard, **zero-residual H.264 B-frame bitstreams** (`102 KB` each) and runs them on idle fixed-function video decode silicon (AMD/Intel/NVIDIA **Vulkan Video**, Apple **VideoToolbox**, Windows **D3D11VA**, NVIDIA **NVDEC**, or bit-exact CPU fallback).

Because every frame is computed strictly via H.264 motion-compensated bi-prediction (`pred = (A + B + 1) >> 1`) with deblocking disabled, inference is **bit-for-bit identical** across hardware vendors (`0 / 27,648` output byte differences vs CPU FFmpeg) and uses **zero CUDA, ROCm, Metal, PyTorch, or ONNX runtime**.

> Inspired by [`alesha-pro/weird-silicon` (`01-silicon-bframe`)](https://github.com/alesha-pro/weird-silicon/tree/main/01-silicon-bframe), extended from single-plane denoising into multi-plane facial anatomy detection, dedicated motion masks, persistent zero-flush streaming, native OBS Studio integration, Linux virtual cameras, and MCP agent telemetry.

---

## Features

- **Native OBS Studio Filter Plugin (`obs-zeroshader`)**: Drop onto any Webcam or Media Source in OBS for GUI-controlled **Center-Stage Auto-Frame**, **Face Privacy Blur**, **Debug Boxes + Motion Tint**, or **Telemetry Only**.
- **Standalone Virtual Camera (`zeroshader`)**: Feed a real webcam (`/dev/video0`), RTSP stream, or any looping video file into `v4l2loopback` (`/dev/video10`) so OBS, Discord, Chrome, and Zoom see a processed live camera feed.
- **Hot-Swap Multi-Model Engine**: Swaps between Face (`partface_v4.h264`, 102 KB) and Motion (`triplane_v3.h264`, 102 KB) on **one persistent decoder session** with **0 DPB flushes** (6-byte H.264 AUD termination).
- **MCP Server (`zeroshader-mcp`)**: Zero-dependency Python stdlib MCP server so Claude Desktop, Cursor, and other AI agents can read live face count, bounding boxes, presence state, and motion percentage, or inspect local videos on H.264 silicon.
- **OBS WebSocket v5 Bridge (`zeroshader-obs-bridge`)**: Drives OBS `SetSceneItemTransform` auto-framing and automatic `Main <-> BRB` presence scene switching over OBS WebSocket v5 (SHA-256 auth).

---

## Quick Install

### Native OBS Studio GUI Plugin Installers (Recommended)

Download the installer for your OS from **[GitHub Releases](https://github.com/mellowmarshall/zeroshader/releases/latest)** and restart OBS Studio:

| Platform | GUI Installer | Installs To |
| :--- | :--- | :--- |
| **Windows (x64)** | `obs-zeroshader-windows-x64-installer.exe` | `%ProgramData%\obs-studio\plugins\obs-zeroshader\` |
| **macOS (Apple Silicon & Intel)** | `obs-zeroshader-macos-universal.pkg` | `~/Library/Application Support/obs-studio/plugins/obs-zeroshader.plugin` |
| **Linux (Ubuntu / Debian)** | `obs-zeroshader-linux-x86_64.deb` | `/usr/lib/x86_64-linux-gnu/obs-plugins/obs-zeroshader.so` |

### 1-Line Full Install (CLI + OBS Plugin + MCP Server)

**Linux & macOS:**

```bash
curl -fsSL https://raw.githubusercontent.com/mellowmarshall/zeroshader/main/scripts/install.sh | bash
```

**Windows (PowerShell):**

```powershell
irm https://raw.githubusercontent.com/mellowmarshall/zeroshader/main/scripts/install.ps1 | iex
```

---

## Using the OBS Studio GUI Plugin

1. Run the native GUI installer above (or the 1-line installer).
2. Restart OBS Studio.
3. Right-click any **Video Capture Device** or **Media Source** -> **Filters** -> **`+`** -> **ZeroShader H.264 CV (0% GPU Shaders)**.
4. Choose:
   - **CV Mode**: `Face Detection (3-Part Anatomy)`, `Motion Mask`, or `Face + Motion (Hot-Swap)`
   - **Video Effect**: `Center-Stage Auto-Frame`, `Face Privacy Blur`, `Debug Boxes + Motion Tint`, or `Telemetry Only`
   - **H.264 Decoder ASIC**: `Auto` (selects Vulkan / VideoToolbox / D3D11VA / CUDA automatically)
   - **Write Live MCP State JSON**: exposes live detections to `zeroshader-mcp`.

---

## Standalone Virtual Camera (Linux `v4l2loopback`)

Create a virtual camera device:

```bash
sudo modprobe v4l2loopback devices=1 video_nr=10 card_label="ZeroShader Cam" exclusive_caps=1
```

Stream a real webcam **or** loop any video file into `/dev/video10`:

```bash
zeroshader \
  --input your-video.mp4 --loop --fps 20 \
  --mode face --effect autoframe --backend auto \
  --v4l2-out /dev/video10 \
  --json-sock /tmp/zeroshader.sock \
  --state-file /tmp/zeroshader_state.json
```

Now select **ZeroShader Cam** in OBS, Discord, Chrome, or Zoom.

---

## MCP Server Setup (Claude Desktop / Cursor / T3 Code)

Add `zeroshader-mcp` to your MCP client configuration:

```json
{
  "mcpServers": {
    "zeroshader": {
      "command": "zeroshader-mcp"
    }
  }
}
```

Available MCP tools:
- `get_camera_state` — live face count, normalized bounding boxes, motion %, presence, active ASIC backend, decode latency
- `wait_for_presence_change` — wait up to 60s for someone to enter or leave frame
- `inspect_video` — run ZeroShader on a local video file and return ASIC detections
- `get_environment_status` — check binary, OBS plugin install path, and V4L2 camera devices

---

## Bundled 102 KB Models & Benchmarks

Both models run across 3 parallel YUV420p planes (`Y` 96×96 + `Cb` 48×48 + `Cr` 48×48 = 96 parallel channels, 28 B-frames / 56 B-slices, 0 residual coefficients):

| Model | Size | Architecture | Verified Metric (Unseen Video) |
| :--- | :---: | :--- | :--- |
| `models/partface_v4.h264` | 103 KB | `Y`: Eyes+Triangle (96×96 gray) · `Cb`: Nose+Mouth · `Cr`: Head+Shoulders | **0.934 F1** (98.1% precision, 0 FP on cars & empty hallway) |
| `models/triplane_v3.h264` | 102 KB | `Y`: Face · `Cb`: Dedicated Temporal Motion Mask · `Cr`: Skin/Context | **0.626 IoU** motion mask on unseen traffic |

Measured on AMD Radeon RX 6900 XT (Vulkan Video, persistent session):
- **I_PCM pack time:** `0.10 ms`
- **Hardware decode latency:** `38–44 ms` (`23–27 FPS` decode-only, `0` DPB flushes)
- **Bit-exactness:** `0 / 27,648` output tile byte differences vs CPU FFmpeg (`test_core_bitexact`)
- **GPU shader utilization:** `0%`

---

## Building from Source

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DBUILD_OBS_PLUGIN=ON -DBUILD_TESTS=ON
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

Install the Python MCP package + optional OBS WebSocket v5 bridge:

```bash
pip install ./mcp            # zero-dependency MCP server
pip install "./mcp[obs]"     # adds zeroshader-obs-bridge (websockets)
```

---

## License

MIT — see [LICENSE](LICENSE).
