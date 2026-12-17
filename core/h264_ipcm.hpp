#pragma once
// ZeroShader: Fast H.264 Annex B I_PCM IDR encoder and zero-residual neural bitstream loader.
// Packs 96x96 Y + 48x48 Cb + 48x48 Cr feature tiles into a 768x384 yuv420p I_PCM IDR in ~0.10 ms.

#include <bit>
#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace zeroshader {

constexpr int CANVAS_W = 768;
constexpr int CANVAS_H = 384;
constexpr int UV_W = CANVAS_W / 2;   // 384
constexpr int UV_H = CANVAS_H / 2;   // 192
constexpr int LUMA_TILE = 96;
constexpr int CHROMA_TILE = 48;

class BitWriter {
public:
    explicit BitWriter(size_t reserve_bytes = 512 * 1024) { buf_.reserve(reserve_bytes); }

    inline void write_bit(int bit) {
        cur_ = (cur_ << 1) | static_cast<uint32_t>(bit & 1);
        if (++nbits_ == 8) {
            buf_.push_back(static_cast<uint8_t>(cur_));
            cur_ = 0;
            nbits_ = 0;
        }
    }

    inline void write_bits(uint32_t val, int n) {
        for (int i = n - 1; i >= 0; --i) write_bit(static_cast<int>((val >> i) & 1u));
    }

    inline void write_ue(uint32_t val) {
        uint32_t code_num = val + 1u;
        int k = 31 - std::countl_zero(code_num);
        if (k > 0) write_bits(0u, k);
        write_bits(code_num, k + 1);
    }

    inline void write_se(int32_t val) {
        uint32_t code_num = (val == 0) ? 0u : (val > 0 ? static_cast<uint32_t>(2 * val - 1) : static_cast<uint32_t>(-2 * val));
        write_ue(code_num);
    }

    inline void align_zero() {
        while (nbits_ != 0) write_bit(0);
    }

    inline void write_bytes_aligned(const uint8_t* data, size_t len) {
        assert(nbits_ == 0);
        buf_.insert(buf_.end(), data, data + len);
    }

    inline void rbsp_trailing_bits() {
        write_bit(1);
        align_zero();
    }

    const std::vector<uint8_t>& rbsp() const { return buf_; }

private:
    std::vector<uint8_t> buf_;
    uint32_t cur_ = 0;
    int nbits_ = 0;
};

inline std::vector<uint8_t> make_annexb_nal(uint8_t nal_ref_idc, uint8_t nal_unit_type, const std::vector<uint8_t>& rbsp) {
    std::vector<uint8_t> out;
    out.reserve(rbsp.size() + rbsp.size() / 64 + 16);
    out.push_back(0);
    out.push_back(0);
    out.push_back(0);
    out.push_back(1);
    out.push_back(static_cast<uint8_t>(((nal_ref_idc & 3u) << 5) | (nal_unit_type & 0x1Fu)));

    int zeros = 0;
    for (uint8_t b : rbsp) {
        if (zeros == 2 && b <= 3) {
            out.push_back(3);
            zeros = 0;
        }
        out.push_back(b);
        zeros = (b == 0) ? (zeros + 1) : 0;
    }
    return out;
}

inline std::vector<uint8_t> encode_idr_ipcm(
    const uint8_t* y_plane,
    const uint8_t* u_plane,
    const uint8_t* v_plane,
    uint32_t idr_pic_id = 0,
    bool long_term_ref = true) {

    BitWriter bw(CANVAS_W * CANVAS_H * 3 / 2 + 4096);
    bw.write_ue(0);
    bw.write_ue(7);
    bw.write_ue(0);
    bw.write_bits(0, 8);
    bw.write_ue(idr_pic_id);
    bw.write_bits(0, 8);
    bw.write_bit(0);
    bw.write_bit(long_term_ref ? 1 : 0);
    bw.write_se(0);
    bw.write_ue(1);  // disable_deblocking_filter_idc = 1

    constexpr int mb_w = CANVAS_W / 16;
    constexpr int mb_h = CANVAS_H / 16;
    uint8_t blk[256 + 64 + 64];

    for (int my = 0; my < mb_h; ++my) {
        for (int mx = 0; mx < mb_w; ++mx) {
            bw.write_ue(25);  // I_PCM
            bw.align_zero();
            uint8_t* dst = blk;
            for (int r = 0; r < 16; ++r) {
                std::memcpy(dst, y_plane + (my * 16 + r) * CANVAS_W + mx * 16, 16);
                dst += 16;
            }
            for (int r = 0; r < 8; ++r) {
                std::memcpy(dst, u_plane + (my * 8 + r) * UV_W + mx * 8, 8);
                dst += 8;
            }
            for (int r = 0; r < 8; ++r) {
                std::memcpy(dst, v_plane + (my * 8 + r) * UV_W + mx * 8, 8);
                dst += 8;
            }
            bw.write_bytes_aligned(blk, sizeof(blk));
        }
    }
    bw.rbsp_trailing_bits();
    return make_annexb_nal(3, 5, bw.rbsp());
}

struct H264Model {
    std::string name;
    std::vector<uint8_t> sps_pps;
    std::vector<std::vector<uint8_t>> bframe_packets;
};

inline H264Model load_h264_model(const std::string& path, const std::string& name, int slices_per_frame = 2) {
    std::ifstream ifs(path, std::ios::binary | std::ios::ate);
    if (!ifs) throw std::runtime_error("Cannot open H.264 model: " + path);
    size_t sz = static_cast<size_t>(ifs.tellg());
    ifs.seekg(0);
    std::vector<uint8_t> raw(sz);
    ifs.read(reinterpret_cast<char*>(raw.data()), static_cast<std::streamsize>(sz));

    std::vector<size_t> starts;
    for (size_t i = 0; i + 3 < sz; ++i) {
        if (raw[i] == 0 && raw[i + 1] == 0 && raw[i + 2] == 0 && raw[i + 3] == 1) {
            starts.push_back(i);
            i += 3;
        }
    }

    H264Model m;
    m.name = name;
    std::vector<std::vector<uint8_t>> b_slices;
    for (size_t idx = 0; idx < starts.size(); ++idx) {
        size_t s = starts[idx];
        size_t e = (idx + 1 < starts.size()) ? starts[idx + 1] : sz;
        uint8_t ntype = raw[s + 4] & 0x1Fu;
        if (ntype == 7 || ntype == 8) {
            m.sps_pps.insert(m.sps_pps.end(), raw.begin() + static_cast<std::ptrdiff_t>(s), raw.begin() + static_cast<std::ptrdiff_t>(e));
        } else if (ntype == 1) {
            b_slices.emplace_back(raw.begin() + static_cast<std::ptrdiff_t>(s), raw.begin() + static_cast<std::ptrdiff_t>(e));
        }
    }

    if (b_slices.empty() || (b_slices.size() % static_cast<size_t>(slices_per_frame) != 0)) {
        throw std::runtime_error("Unexpected B-slice count in " + path);
    }
    for (size_t i = 0; i < b_slices.size(); i += static_cast<size_t>(slices_per_frame)) {
        std::vector<uint8_t> au;
        for (int k = 0; k < slices_per_frame; ++k) {
            au.insert(au.end(), b_slices[i + static_cast<size_t>(k)].begin(), b_slices[i + static_cast<size_t>(k)].end());
        }
        m.bframe_packets.push_back(std::move(au));
    }
    return m;
}

inline std::string resolve_model_path(const std::string& explicit_path, const std::string& filename, const std::string& argv0 = "") {
    namespace fs = std::filesystem;
    if (!explicit_path.empty()) return explicit_path;

    std::vector<fs::path> candidates;
    if (const char* env_dir = std::getenv("ZEROSHADER_MODELS_DIR"); env_dir && *env_dir) {
        candidates.push_back(fs::path(env_dir) / filename);
    }
    if (!argv0.empty()) {
        std::error_code ec;
        fs::path exe_dir = fs::weakly_canonical(fs::path(argv0), ec).parent_path();
        if (!exe_dir.empty()) {
            candidates.push_back(exe_dir / "models" / filename);
            candidates.push_back(exe_dir.parent_path() / "share" / "zeroshader" / "models" / filename);
            candidates.push_back(exe_dir.parent_path() / "models" / filename);
        }
    }
    candidates.push_back(fs::path("models") / filename);
    candidates.push_back(fs::path("/usr/local/share/zeroshader/models") / filename);
    candidates.push_back(fs::path("/usr/share/zeroshader/models") / filename);

    for (const auto& p : candidates) {
        std::error_code ec;
        if (fs::is_regular_file(p, ec)) return p.string();
    }
    throw std::runtime_error("Model file not found: " + filename + " (set --face-model/--motion-model or ZEROSHADER_MODELS_DIR)");
}

inline void pack_tiles_into_canvas(
    uint8_t* canvas, int cw, int ch,
    const uint8_t* cur_rgb, int tw, int th,
    const uint8_t* prev_rgb = nullptr) {
    std::memset(canvas, 0, static_cast<size_t>(cw) * static_cast<size_t>(ch));
    for (int y = 0; y < th; ++y) {
        const uint8_t* src = cur_rgb + y * tw * 3;
        uint8_t* r_dst = canvas + y * cw + 0 * tw;
        uint8_t* g_dst = canvas + y * cw + 1 * tw;
        uint8_t* b_dst = canvas + y * cw + 2 * tw;
        for (int x = 0; x < tw; ++x) {
            r_dst[x] = src[x * 3 + 0];
            g_dst[x] = src[x * 3 + 1];
            b_dst[x] = src[x * 3 + 2];
        }
    }
    if (prev_rgb) {
        for (int y = 0; y < th; ++y) {
            const uint8_t* src = prev_rgb + y * tw * 3;
            uint8_t* r_dst = canvas + y * cw + 3 * tw;
            uint8_t* g_dst = canvas + y * cw + 4 * tw;
            uint8_t* b_dst = canvas + y * cw + 5 * tw;
            for (int x = 0; x < tw; ++x) {
                r_dst[x] = src[x * 3 + 0];
                g_dst[x] = src[x * 3 + 1];
                b_dst[x] = src[x * 3 + 2];
            }
        }
    }
}

inline void rgb96_to_gray3(const uint8_t* rgb, uint8_t* gray3) {
    for (int i = 0; i < LUMA_TILE * LUMA_TILE; ++i) {
        int g = (77 * rgb[i * 3 + 0] + 150 * rgb[i * 3 + 1] + 29 * rgb[i * 3 + 2] + 128) >> 8;
        uint8_t gv = static_cast<uint8_t>(g > 255 ? 255 : g);
        gray3[i * 3 + 0] = gv;
        gray3[i * 3 + 1] = gv;
        gray3[i * 3 + 2] = gv;
    }
}

}  // namespace zeroshader
