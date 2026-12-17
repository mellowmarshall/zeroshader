// Real C++ bit-exact test: runs both bundled 102 KB .h264 neural models on the active
// hardware H.264 decoder ASIC (when present) and verifies 0 / 27,648 byte diffs vs CPU FFmpeg
// and 0 DPB flushes on hot-swapped persistent inference.

#include "cv_postproc.hpp"
#include "decoder_session.hpp"
#include "h264_ipcm.hpp"

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <vector>

int main(int argc, char** argv) {
    try {
        std::string models_dir = (argc > 1) ? argv[1] : "models";
        auto face_model = zeroshader::load_h264_model((std::filesystem::path(models_dir) / "partface_v4.h264").string(), "partface_v4", 2);
        auto mot_model = zeroshader::load_h264_model((std::filesystem::path(models_dir) / "triplane_v3.h264").string(), "triplane_v3", 2);

        // Deterministic textured test pattern (non-trivial gradients + contrast edges)
        std::vector<uint8_t> cur96(96 * 96 * 3), prv96(96 * 96 * 3), gray96(96 * 96 * 3);
        std::vector<uint8_t> cur48(48 * 48 * 3), prv48(48 * 48 * 3);
        for (int y = 0; y < 96; ++y) {
            for (int x = 0; x < 96; ++x) {
                int i = (y * 96 + x) * 3;
                cur96[i + 0] = static_cast<uint8_t>((x * 3 + y) & 255);
                cur96[i + 1] = static_cast<uint8_t>((y * 2 + 40) & 255);
                cur96[i + 2] = static_cast<uint8_t>(((x ^ y) * 2) & 255);
                prv96[i + 0] = static_cast<uint8_t>(((x + 4) * 3 + y) & 255);
                prv96[i + 1] = cur96[i + 1];
                prv96[i + 2] = cur96[i + 2];
            }
        }
        for (int y = 0; y < 48; ++y) {
            for (int x = 0; x < 48; ++x) {
                int i = (y * 48 + x) * 3;
                cur48[i + 0] = cur96[(y * 2 * 96 + x * 2) * 3 + 0];
                cur48[i + 1] = cur96[(y * 2 * 96 + x * 2) * 3 + 1];
                cur48[i + 2] = cur96[(y * 2 * 96 + x * 2) * 3 + 2];
                prv48[i + 0] = prv96[(y * 2 * 96 + x * 2) * 3 + 0];
                prv48[i + 1] = prv96[(y * 2 * 96 + x * 2) * 3 + 1];
                prv48[i + 2] = prv96[(y * 2 * 96 + x * 2) * 3 + 2];
            }
        }

        std::vector<uint8_t> y_can(zeroshader::CANVAS_W * zeroshader::CANVAS_H);
        std::vector<uint8_t> u_can(zeroshader::UV_W * zeroshader::UV_H);
        std::vector<uint8_t> v_can(zeroshader::UV_W * zeroshader::UV_H);

        zeroshader::PersistentDecoder auto_dec("auto");
        zeroshader::PersistentDecoder cpu_dec("cpu");

        // Test 1: Face model (partface_v4.h264)
        zeroshader::rgb96_to_gray3(cur96.data(), gray96.data());
        zeroshader::pack_tiles_into_canvas(y_can.data(), zeroshader::CANVAS_W, zeroshader::CANVAS_H, gray96.data(), 96, 96);
        zeroshader::pack_tiles_into_canvas(u_can.data(), zeroshader::UV_W, zeroshader::UV_H, cur48.data(), 48, 48);
        zeroshader::pack_tiles_into_canvas(v_can.data(), zeroshader::UV_W, zeroshader::UV_H, cur48.data(), 48, 48);

        zeroshader::TriPlaneOutput out_auto{}, out_cpu{};
        auto_dec.infer(y_can.data(), u_can.data(), v_can.data(), face_model, out_auto);
        cpu_dec.infer(y_can.data(), u_can.data(), v_can.data(), face_model, out_cpu);

        int diffs_face = 0;
        const auto* a = reinterpret_cast<const uint8_t*>(&out_auto);
        const auto* b = reinterpret_cast<const uint8_t*>(&out_cpu);
        for (size_t i = 0; i < sizeof(out_auto); ++i) diffs_face += (a[i] != b[i]);

        // Test 2: Hot-swap to Motion model (triplane_v3.h264) on the SAME persistent decoder!
        zeroshader::pack_tiles_into_canvas(y_can.data(), zeroshader::CANVAS_W, zeroshader::CANVAS_H, cur96.data(), 96, 96, prv96.data());
        zeroshader::pack_tiles_into_canvas(u_can.data(), zeroshader::UV_W, zeroshader::UV_H, cur48.data(), 48, 48, prv48.data());
        zeroshader::pack_tiles_into_canvas(v_can.data(), zeroshader::UV_W, zeroshader::UV_H, cur48.data(), 48, 48, prv48.data());

        zeroshader::TriPlaneOutput mot_auto{}, mot_cpu{};
        auto_dec.infer(y_can.data(), u_can.data(), v_can.data(), mot_model, mot_auto);
        cpu_dec.infer(y_can.data(), u_can.data(), v_can.data(), mot_model, mot_cpu);

        int diffs_mot = 0;
        const auto* ma = reinterpret_cast<const uint8_t*>(&mot_auto);
        const auto* mb = reinterpret_cast<const uint8_t*>(&mot_cpu);
        for (size_t i = 0; i < sizeof(mot_auto); ++i) diffs_mot += (ma[i] != mb[i]);

        std::printf("[test_core_bitexact] backend=%s | face_diffs=%d/%zu | motion_diffs=%d/%zu | flushes=%d\n",
                    auto_dec.active_backend().c_str(), diffs_face, sizeof(out_auto),
                    diffs_mot, sizeof(mot_auto), auto_dec.flush_count());

        if (diffs_face != 0 || diffs_mot != 0 || auto_dec.flush_count() != 0) {
            std::fprintf(stderr, "FAIL: expected 0 diffs and 0 flushes\n");
            return 1;
        }
        std::printf("PASS: Bit-exact hot-swap verified!\n");
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "FAIL: %s\n", e.what());
        return 1;
    }
}
