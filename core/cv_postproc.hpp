#pragma once
// ZeroShader: Pure C++20 post-processing for 3-Part Facial Anatomy, Motion Mask,
// Box-IoU NMS, live streaming effects (boxes, privacy blur, Center-Stage auto-frame),
// and atomic JSON telemetry formatting.

#include "decoder_session.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <queue>
#include <sstream>
#include <string>
#include <vector>

namespace zeroshader {

struct FaceBox {
    float x, y, w, h;  // normalized [0, 1]
    int cx, cy;        // 96x96 peak
    float score;
};

inline float box_iou(const FaceBox& a, const FaceBox& b) {
    float ix1 = std::max(a.x, b.x);
    float iy1 = std::max(a.y, b.y);
    float ix2 = std::min(a.x + a.w, b.x + b.w);
    float iy2 = std::min(a.y + a.h, b.y + b.h);
    float inter = std::max(0.0f, ix2 - ix1) * std::max(0.0f, iy2 - iy1);
    float uni = a.w * a.h + b.w * b.h - inter;
    return (uni > 1e-9f) ? (inter / uni) : 0.0f;
}

inline void upsample_48_to_96(const uint8_t* src48, uint8_t* dst96) {
    for (int y = 0; y < 96; ++y) {
        float sy = (y + 0.5f) * 0.5f - 0.5f;
        int y0 = std::clamp(static_cast<int>(std::floor(sy)), 0, 47);
        int y1 = std::min(47, y0 + 1);
        float fy = std::clamp(sy - y0, 0.0f, 1.0f);
        for (int x = 0; x < 96; ++x) {
            float sx = (x + 0.5f) * 0.5f - 0.5f;
            int x0 = std::clamp(static_cast<int>(std::floor(sx)), 0, 47);
            int x1 = std::min(47, x0 + 1);
            float fx = std::clamp(sx - x0, 0.0f, 1.0f);
            float v00 = src48[y0 * 48 + x0];
            float v01 = src48[y0 * 48 + x1];
            float v10 = src48[y1 * 48 + x0];
            float v11 = src48[y1 * 48 + x1];
            float v = (1.0f - fy) * ((1.0f - fx) * v00 + fx * v01) + fy * ((1.0f - fx) * v10 + fx * v11);
            dst96[y * 96 + x] = static_cast<uint8_t>(std::clamp(static_cast<int>(std::lround(v)), 0, 255));
        }
    }
}

inline std::vector<FaceBox> decode_3part_faces(const TriPlaneOutput& out, int peak_thresh = 115, int mask_thresh = 65, float nms_iou = 0.25f) {
    uint8_t cb_nm[96 * 96], cr_hd[96 * 96], cr_hs[96 * 96], vote3[96 * 96];
    upsample_48_to_96(out.cb_tile0, cb_nm);
    upsample_48_to_96(out.cr_tile0, cr_hd);
    upsample_48_to_96(out.cr_tile1, cr_hs);

    for (int y = 0; y < 96; ++y) {
        for (int x = 0; x < 96; ++x) {
            float ye = (y >= 2) ? static_cast<float>(out.y_tile0[(y - 2) * 96 + x]) : 0.0f;
            float yt = static_cast<float>(out.y_tile1[y * 96 + x]);
            float cb = (y + 2 < 96) ? static_cast<float>(cb_nm[(y + 2) * 96 + x]) : 0.0f;
            float cr = static_cast<float>(cr_hd[y * 96 + x]);
            float prod = (0.5f * ye + 0.5f * yt) * cb * cr;
            vote3[y * 96 + x] = static_cast<uint8_t>(std::clamp(static_cast<int>(std::cbrt(std::max(0.0f, prod))), 0, 255));
        }
    }

    struct Peak { int x, y; uint8_t val; };
    std::vector<Peak> peaks;
    for (int y = 0; y < 96; ++y) {
        for (int x = 0; x < 96; ++x) {
            uint8_t v = vote3[y * 96 + x];
            if (v < peak_thresh) continue;
            bool is_max = true;
            for (int dy = -3; dy <= 3 && is_max; ++dy) {
                int ny = y + dy;
                if (ny < 0 || ny >= 96) continue;
                for (int dx = -3; dx <= 3; ++dx) {
                    int nx = x + dx;
                    if (nx < 0 || nx >= 96) continue;
                    if (vote3[ny * 96 + nx] > v) { is_max = false; break; }
                }
            }
            if (is_max) peaks.push_back({x, y, v});
        }
    }
    std::sort(peaks.begin(), peaks.end(), [](const Peak& a, const Peak& b) { return a.val > b.val; });

    int labels[96 * 96] = {0};
    struct Comp { int minx = 96, miny = 96, maxx = -1, maxy = -1; };
    std::vector<Comp> comps(1);
    std::queue<int> q;
    for (int y = 0; y < 96; ++y) {
        for (int x = 0; x < 96; ++x) {
            int idx = y * 96 + x;
            if (cr_hs[idx] < mask_thresh || labels[idx] != 0) continue;
            int id = static_cast<int>(comps.size());
            comps.push_back({});
            labels[idx] = id;
            q.push(idx);
            while (!q.empty()) {
                int cur = q.front(); q.pop();
                int cy = cur / 96, cx = cur % 96;
                auto& c = comps[static_cast<size_t>(id)];
                c.minx = std::min(c.minx, cx); c.maxx = std::max(c.maxx, cx);
                c.miny = std::min(c.miny, cy); c.maxy = std::max(c.maxy, cy);
                for (int dy = -1; dy <= 1; ++dy) {
                    for (int dx = -1; dx <= 1; ++dx) {
                        int ny = cy + dy, nx = cx + dx;
                        if (ny < 0 || ny >= 96 || nx < 0 || nx >= 96) continue;
                        int ni = ny * 96 + nx;
                        if (cr_hs[ni] >= mask_thresh && labels[ni] == 0) {
                            labels[ni] = id;
                            q.push(ni);
                        }
                    }
                }
            }
        }
    }

    std::vector<FaceBox> kept;
    for (size_t i = 0; i < peaks.size() && i < 12; ++i) {
        int cx = peaks[i].x, cy = peaks[i].y;
        int lbl = labels[cy * 96 + cx];
        float x1, y1, bw, bh;
        if (lbl > 0) {
            const auto& c = comps[static_cast<size_t>(lbl)];
            x1 = static_cast<float>(c.minx);
            y1 = static_cast<float>(c.miny);
            bw = static_cast<float>(c.maxx - c.minx + 1);
            bh = static_cast<float>(c.maxy - c.miny + 1);
            if (bw > 30.0f || bh > 34.0f) {
                bw = std::min(bw, 19.0f);
                bh = std::min(bh, 23.0f);
                x1 = cx - bw * 0.5f;
                y1 = cy - bh * 0.5f;
            }
        } else {
            bw = 14.0f; bh = 17.0f;
            x1 = cx - bw * 0.5f; y1 = cy - bh * 0.5f;
        }
        FaceBox cand{x1 / 96.0f, y1 / 96.0f, bw / 96.0f, bh / 96.0f, cx, cy, peaks[i].val / 255.0f};
        bool dup = false;
        for (const auto& k : kept) {
            int dx = cx - k.cx, dy = cy - k.cy;
            if (box_iou(cand, k) >= nms_iou || (dx * dx + dy * dy < 14 * 14)) { dup = true; break; }
        }
        if (!dup) {
            kept.push_back(cand);
            if (kept.size() >= 6) break;
        }
    }
    return kept;
}

inline float compute_motion_pct(const TriPlaneOutput& out, uint8_t thresh = 60) {
    int active = 0;
    for (int i = 0; i < CHROMA_TILE * CHROMA_TILE; ++i) {
        if (out.cb_tile0[i] >= thresh) ++active;
    }
    return static_cast<float>(active) / static_cast<float>(CHROMA_TILE * CHROMA_TILE);
}

inline void draw_rect_rgb24(uint8_t* rgb, int w, int h, int x1, int y1, int x2, int y2, uint8_t r, uint8_t g, uint8_t b, int thick = 2) {
    x1 = std::clamp(x1, 0, w - 1); x2 = std::clamp(x2, 0, w - 1);
    y1 = std::clamp(y1, 0, h - 1); y2 = std::clamp(y2, 0, h - 1);
    for (int t = 0; t < thick; ++t) {
        for (int x = x1; x <= x2; ++x) {
            for (int y : {std::min(h - 1, y1 + t), std::max(0, y2 - t)}) {
                uint8_t* p = rgb + (y * w + x) * 3; p[0] = r; p[1] = g; p[2] = b;
            }
        }
        for (int y = y1; y <= y2; ++y) {
            for (int x : {std::min(w - 1, x1 + t), std::max(0, x2 - t)}) {
                uint8_t* p = rgb + (y * w + x) * 3; p[0] = r; p[1] = g; p[2] = b;
            }
        }
    }
}

inline void apply_motion_tint_rgb24(uint8_t* rgb, int w, int h, const TriPlaneOutput& mot_out, uint8_t thresh = 60) {
    for (int y = 0; y < h; ++y) {
        int my = (y * CHROMA_TILE) / h;
        for (int x = 0; x < w; ++x) {
            uint8_t m = mot_out.cb_tile0[my * CHROMA_TILE + (x * CHROMA_TILE) / w];
            if (m >= thresh) {
                uint8_t* p = rgb + (y * w + x) * 3;
                p[1] = static_cast<uint8_t>(std::min(255, static_cast<int>(p[1]) + m / 4));
                p[2] = static_cast<uint8_t>(std::min(255, static_cast<int>(p[2]) + m / 2));
            }
        }
    }
}

inline void apply_face_blur_rgb24(uint8_t* rgb, int w, int h, const std::vector<FaceBox>& faces, int block = 14) {
    for (const auto& f : faces) {
        int x1 = std::clamp(static_cast<int>((f.x - 0.015f) * w), 0, w - 1);
        int y1 = std::clamp(static_cast<int>((f.y - 0.015f) * h), 0, h - 1);
        int x2 = std::clamp(static_cast<int>((f.x + f.w + 0.015f) * w), 0, w);
        int y2 = std::clamp(static_cast<int>((f.y + f.h + 0.015f) * h), 0, h);
        for (int by = y1; by < y2; by += block) {
            for (int bx = x1; bx < x2; bx += block) {
                int sr = 0, sg = 0, sb = 0, cnt = 0;
                int ey = std::min(y2, by + block), ex = std::min(x2, bx + block);
                for (int y = by; y < ey; ++y) {
                    for (int x = bx; x < ex; ++x) {
                        uint8_t* p = rgb + (y * w + x) * 3;
                        sr += p[0]; sg += p[1]; sb += p[2]; ++cnt;
                    }
                }
                if (cnt == 0) continue;
                uint8_t mr = static_cast<uint8_t>(sr / cnt);
                uint8_t mg = static_cast<uint8_t>(sg / cnt);
                uint8_t mb = static_cast<uint8_t>(sb / cnt);
                for (int y = by; y < ey; ++y) {
                    for (int x = bx; x < ex; ++x) {
                        uint8_t* p = rgb + (y * w + x) * 3;
                        p[0] = mr; p[1] = mg; p[2] = mb;
                    }
                }
            }
        }
    }
}

struct AutoFramer {
    float cx = 0.5f, cy = 0.5f, zoom = 1.0f;

    void update_and_render(const uint8_t* src_rgb, uint8_t* dst_rgb, int w, int h, const std::vector<FaceBox>& faces) {
        float tcx = 0.5f, tcy = 0.5f, tzoom = 1.0f;
        if (!faces.empty()) {
            float minx = 1.0f, miny = 1.0f, maxx = 0.0f, maxy = 0.0f;
            for (const auto& f : faces) {
                minx = std::min(minx, f.x);
                miny = std::min(miny, f.y);
                maxx = std::max(maxx, f.x + f.w);
                maxy = std::max(maxy, f.y + f.h);
            }
            tcx = 0.5f * (minx + maxx);
            tcy = 0.5f * (miny + maxy) + 0.04f;
            float span = std::max(maxx - minx, maxy - miny);
            tzoom = std::clamp(0.42f / std::max(span, 0.16f), 1.15f, 1.85f);
        }
        cx = 0.88f * cx + 0.12f * tcx;
        cy = 0.88f * cy + 0.12f * tcy;
        zoom = 0.90f * zoom + 0.10f * tzoom;

        float cw = 1.0f / zoom, ch = 1.0f / zoom;
        float x0 = std::clamp(cx - 0.5f * cw, 0.0f, 1.0f - cw);
        float y0 = std::clamp(cy - 0.5f * ch, 0.0f, 1.0f - ch);
        for (int y = 0; y < h; ++y) {
            float sy = (y0 + (y + 0.5f) / h * ch) * (h - 1);
            int sy0 = std::clamp(static_cast<int>(sy), 0, h - 1);
            int sy1 = std::min(h - 1, sy0 + 1);
            float fy = sy - sy0;
            for (int x = 0; x < w; ++x) {
                float sx = (x0 + (x + 0.5f) / w * cw) * (w - 1);
                int sx0 = std::clamp(static_cast<int>(sx), 0, w - 1);
                int sx1 = std::min(w - 1, sx0 + 1);
                float fx = sx - sx0;
                const uint8_t* p00 = src_rgb + (sy0 * w + sx0) * 3;
                const uint8_t* p01 = src_rgb + (sy0 * w + sx1) * 3;
                const uint8_t* p10 = src_rgb + (sy1 * w + sx0) * 3;
                const uint8_t* p11 = src_rgb + (sy1 * w + sx1) * 3;
                uint8_t* d = dst_rgb + (y * w + x) * 3;
                for (int c = 0; c < 3; ++c) {
                    float v = (1.0f - fy) * ((1.0f - fx) * p00[c] + fx * p01[c]) + fy * ((1.0f - fx) * p10[c] + fx * p11[c]);
                    d[c] = static_cast<uint8_t>(std::clamp(static_cast<int>(v + 0.5f), 0, 255));
                }
            }
        }
    }
};

inline std::string format_telemetry_json(
    int frame_num, int vw, int vh,
    double dec_ms, float motion_pct,
    const std::string& backend,
    const std::vector<FaceBox>& faces) {
    auto ts_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    std::ostringstream oss;
    oss << "{\"frame\":" << frame_num << ",\"ts_ms\":" << ts_ms
        << ",\"w\":" << vw << ",\"h\":" << vh
        << ",\"backend\":\"" << backend << "\""
        << ",\"dec_ms\":" << dec_ms << ",\"motion_pct\":" << motion_pct
        << ",\"face_count\":" << faces.size() << ",\"faces\":[";
    for (size_t i = 0; i < faces.size(); ++i) {
        if (i) oss << ",";
        oss << "{\"x\":" << faces[i].x << ",\"y\":" << faces[i].y
            << ",\"w\":" << faces[i].w << ",\"h\":" << faces[i].h
            << ",\"score\":" << faces[i].score << "}";
    }
    oss << "]}\n";
    return oss.str();
}

inline void write_state_file_atomic(const std::string& path, const std::string& json_line) {
    std::string tmp = path + ".tmp";
    {
        std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
        if (!ofs) return;
        ofs.write(json_line.data(), static_cast<std::streamsize>(json_line.size()));
    }
    std::error_code ec;
    std::filesystem::rename(tmp, path, ec);
}

}  // namespace zeroshader
