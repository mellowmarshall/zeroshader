// ZeroShader CLI: Live computer vision on idle H.264 video decoder ASICs (0% GPU shaders).
// Accepts any video file, RTSP stream, or live camera and outputs to v4l2loopback, MP4,
// Unix NDJSON socket, and/or atomic state JSON for MCP & OBS WebSocket bridges.

#include "cv_postproc.hpp"
#include "decoder_session.hpp"
#include "h264_ipcm.hpp"
#include "json_socket.hpp"
#include "v4l2_output.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <memory>
#include <numeric>
#include <string>
#include <thread>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/imgutils.h>
#include <libswscale/swscale.h>
#ifdef ZEROSHADER_HAS_AVDEVICE
#include <libavdevice/avdevice.h>
#endif
}

using Clock = std::chrono::steady_clock;

static std::atomic<bool> g_stop{false};
static void handle_signal(int) { g_stop.store(true); }

struct Config {
    std::string input_video;
    std::string input_format;
    std::string face_model;
    std::string motion_model;
    std::string mode = "face";        // face | motion | both
    std::string effect = "autoframe"; // none | boxes | blur | autoframe
    std::string backend = "auto";     // auto | vulkan | videotoolbox | d3d11va | cuda | cpu
    std::string out_mp4;
    std::string json_out;
    std::string v4l2_out;
    std::string json_sock;
    std::string state_file;
    int max_frames = 0;               // <= 0 means run until EOF (or forever with --loop)
    int start_frame = 0;
    int peak_thresh = 115;
    double target_fps = 0.0;
    bool loop = false;
    bool verify_bitexact = false;
    bool show_version = false;
    bool show_help = false;
};

#ifndef ZEROSHADER_VERSION
#define ZEROSHADER_VERSION "0.2.0"
#endif

static void print_usage() {
    std::printf(
        "ZeroShader v%s — Live CV on H.264 Decoder Silicon (0%% GPU shaders)\n"
        "Usage: zeroshader --input <video|camera|rtsp> [options]\n\n"
        "Options:\n"
        "  --input <path>        Video file, RTSP URL, or camera device (e.g. /dev/video0)\n"
        "  --input-format <fmt>  Optional FFmpeg input format (v4l2, avfoundation, dshow)\n"
        "  --mode <m>            face | motion | both (default: face)\n"
        "  --effect <e>          autoframe | blur | boxes | none (default: autoframe)\n"
        "  --backend <b>         auto | vulkan | videotoolbox | d3d11va | cuda | cpu\n"
        "  --v4l2-out <dev>      Linux v4l2loopback virtual camera (e.g. /dev/video10)\n"
        "  --json-sock <path>    Non-blocking AF_UNIX NDJSON telemetry stream\n"
        "  --state-file <path>   Atomic live JSON snapshot (for MCP / scripts)\n"
        "  --json-out <path>     Write per-frame NDJSON detections to file\n"
        "  --out-mp4 <path>      Render processed output MP4 via ffmpeg\n"
        "  --face-model <path>   Override partface_v4.h264 path\n"
        "  --motion-model <path> Override triplane_v3.h264 path\n"
        "  --thresh <N>          Face peak threshold 60..200 (default: 115)\n"
        "  --fps <N>             Target output pacing FPS (0 = uncapped)\n"
        "  --loop                Loop video input continuously\n"
        "  --max-frames <N>      Stop after N frames (0 = until EOF/SIGINT)\n"
        "  --start-frame <N>     Skip first N frames\n"
        "  --verify-bitexact     Verify HW decoder matches CPU FFmpeg bit-for-bit on frame 0\n"
        "  --version             Print version and exit\n",
        ZEROSHADER_VERSION);
}

static Config parse_args(int argc, char** argv) {
    Config c;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto next = [&]() -> std::string {
            if (i + 1 >= argc) throw std::runtime_error("Missing value for " + a);
            return argv[++i];
        };
        if (a == "-h" || a == "--help") c.show_help = true;
        else if (a == "-v" || a == "--version") c.show_version = true;
        else if (a == "--input") c.input_video = next();
        else if (a == "--input-format") c.input_format = next();
        else if (a == "--face-model") c.face_model = next();
        else if (a == "--motion-model") c.motion_model = next();
        else if (a == "--mode") c.mode = next();
        else if (a == "--effect") c.effect = next();
        else if (a == "--backend") c.backend = next();
        else if (a == "--out-mp4") c.out_mp4 = next();
        else if (a == "--json-out") c.json_out = next();
        else if (a == "--v4l2-out") c.v4l2_out = next();
        else if (a == "--json-sock") c.json_sock = next();
        else if (a == "--state-file") c.state_file = next();
        else if (a == "--max-frames") c.max_frames = std::stoi(next());
        else if (a == "--start-frame") c.start_frame = std::stoi(next());
        else if (a == "--thresh") c.peak_thresh = std::stoi(next());
        else if (a == "--fps") c.target_fps = std::stod(next());
        else if (a == "--loop") c.loop = true;
        else if (a == "--verify-bitexact") c.verify_bitexact = true;
        else throw std::runtime_error("Unknown option: " + a);
    }
    return c;
}

int main(int argc, char** argv) {
    try {
        std::signal(SIGINT, handle_signal);
        std::signal(SIGTERM, handle_signal);
#ifdef SIGPIPE
        std::signal(SIGPIPE, SIG_IGN);
#endif
        av_log_set_level(AV_LOG_ERROR);
#ifdef ZEROSHADER_HAS_AVDEVICE
        avdevice_register_all();
#endif

        Config cfg = parse_args(argc, argv);
        if (cfg.show_version) {
            std::printf("zeroshader %s\n", ZEROSHADER_VERSION);
            return 0;
        }
        if (cfg.show_help || cfg.input_video.empty()) {
            print_usage();
            return cfg.show_help ? 0 : 1;
        }

        const bool run_face = (cfg.mode == "face" || cfg.mode == "both");
        const bool run_motion = (cfg.mode == "motion" || cfg.mode == "both");
        if (!run_face && !run_motion) throw std::runtime_error("Invalid --mode: " + cfg.mode);

        zeroshader::H264Model face_model, motion_model;
        if (run_face) {
            std::string p = zeroshader::resolve_model_path(cfg.face_model, "partface_v4.h264", argv[0]);
            face_model = zeroshader::load_h264_model(p, "partface_v4", 2);
        }
        if (run_motion) {
            std::string p = zeroshader::resolve_model_path(cfg.motion_model, "triplane_v3.h264", argv[0]);
            motion_model = zeroshader::load_h264_model(p, "triplane_v3", 2);
        }

        const AVInputFormat* ifmt = nullptr;
        std::string fmt_name = cfg.input_format;
#if defined(__linux__)
        if (fmt_name.empty() && cfg.input_video.rfind("/dev/video", 0) == 0) fmt_name = "v4l2";
#endif
        if (!fmt_name.empty()) {
            ifmt = av_find_input_format(fmt_name.c_str());
            if (!ifmt) throw std::runtime_error("FFmpeg input format unavailable: " + fmt_name);
        }

        AVFormatContext* fmt = nullptr;
        if (avformat_open_input(&fmt, cfg.input_video.c_str(), ifmt, nullptr) < 0)
            throw std::runtime_error("Cannot open input: " + cfg.input_video);
        if (avformat_find_stream_info(fmt, nullptr) < 0)
            throw std::runtime_error("Cannot read input stream info");
        int vidx = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
        if (vidx < 0) throw std::runtime_error("No video stream found");

        const AVCodec* in_codec = avcodec_find_decoder(fmt->streams[vidx]->codecpar->codec_id);
        AVCodecContext* in_ctx = avcodec_alloc_context3(in_codec);
        avcodec_parameters_to_context(in_ctx, fmt->streams[vidx]->codecpar);
        if (avcodec_open2(in_ctx, in_codec, nullptr) < 0)
            throw std::runtime_error("Cannot open input video decoder");

        const int vw = in_ctx->width, vh = in_ctx->height;
        SwsContext* sws_full = sws_getContext(vw, vh, in_ctx->pix_fmt, vw, vh, AV_PIX_FMT_RGB24, SWS_BILINEAR, nullptr, nullptr, nullptr);
        SwsContext* sws_96 = sws_getContext(vw, vh, in_ctx->pix_fmt, 96, 96, AV_PIX_FMT_RGB24, SWS_AREA, nullptr, nullptr, nullptr);
        SwsContext* sws_48 = sws_getContext(vw, vh, in_ctx->pix_fmt, 48, 48, AV_PIX_FMT_RGB24, SWS_AREA, nullptr, nullptr, nullptr);

        zeroshader::PersistentDecoder dec(cfg.backend);
        std::unique_ptr<zeroshader::V4L2VirtualCam> vcam;
        if (!cfg.v4l2_out.empty()) vcam = std::make_unique<zeroshader::V4L2VirtualCam>(cfg.v4l2_out, vw, vh);
        std::unique_ptr<zeroshader::JsonSocketServer> jsock;
        if (!cfg.json_sock.empty()) jsock = std::make_unique<zeroshader::JsonSocketServer>(cfg.json_sock);

        std::printf("[init] backend=%s | mode=%s | effect=%s | video=%dx%d | v4l2=%s | sock=%s | loop=%d | fps=%.1f\n",
                    dec.active_backend().c_str(), cfg.mode.c_str(), cfg.effect.c_str(), vw, vh,
                    cfg.v4l2_out.empty() ? "off" : cfg.v4l2_out.c_str(),
                    cfg.json_sock.empty() ? "off" : cfg.json_sock.c_str(),
                    cfg.loop ? 1 : 0, cfg.target_fps);
        std::fflush(stdout);

        FILE* out_pipe = nullptr;
        if (!cfg.out_mp4.empty()) {
            std::string cmd = "ffmpeg -y -v error -f rawvideo -pix_fmt rgb24 -s " +
                              std::to_string(vw) + "x" + std::to_string(vh) +
                              " -r 20 -i - -c:v libx264 -pix_fmt yuv420p -crf 20 \"" + cfg.out_mp4 + "\"";
#ifdef _WIN32
            out_pipe = _popen(cmd.c_str(), "wb");
#else
            out_pipe = popen(cmd.c_str(), "w");
#endif
            if (!out_pipe) throw std::runtime_error("Failed to open ffmpeg pipe for --out-mp4");
        }
        std::ofstream json_fs;
        if (!cfg.json_out.empty()) json_fs.open(cfg.json_out);

        std::vector<uint8_t> rgb_full(static_cast<size_t>(vw) * vh * 3), rgb_out(static_cast<size_t>(vw) * vh * 3);
        std::vector<uint8_t> cur96(96 * 96 * 3), prv96(96 * 96 * 3), gray96(96 * 96 * 3);
        std::vector<uint8_t> cur48(48 * 48 * 3), prv48(48 * 48 * 3);
        std::vector<uint8_t> y_can(zeroshader::CANVAS_W * zeroshader::CANVAS_H);
        std::vector<uint8_t> u_can(zeroshader::UV_W * zeroshader::UV_H);
        std::vector<uint8_t> v_can(zeroshader::UV_W * zeroshader::UV_H);
        bool have_prev = false;

        zeroshader::AutoFramer autoframer;
        AVPacket* pkt = av_packet_alloc();
        AVFrame* frm = av_frame_alloc();

        std::vector<double> lat_pack_ms, lat_dec_ms, lat_post_ms, lat_tot_ms;
        constexpr size_t MAX_LAT_SAMPLES = 2000;
        const bool unlimited = (cfg.max_frames <= 0);
        int frame_idx = 0, processed = 0, total_faces_found = 0;
        bool verified = false;
        auto next_frame_tp = Clock::now();
        const auto frame_period = cfg.target_fps > 0.0
            ? std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(1.0 / cfg.target_fps))
            : Clock::duration::zero();

        auto process_frame = [&]() {
            if (g_stop.load()) return;
            if (frame_idx < cfg.start_frame) { ++frame_idx; return; }
            if (!unlimited && processed >= cfg.max_frames) return;

            uint8_t* dst_full[1] = {rgb_full.data()}; int ls_full[1] = {vw * 3};
            uint8_t* dst_96[1] = {cur96.data()};      int ls_96[1] = {96 * 3};
            uint8_t* dst_48[1] = {cur48.data()};      int ls_48[1] = {48 * 3};
            sws_scale(sws_full, frm->data, frm->linesize, 0, vh, dst_full, ls_full);
            sws_scale(sws_96, frm->data, frm->linesize, 0, vh, dst_96, ls_96);
            sws_scale(sws_48, frm->data, frm->linesize, 0, vh, dst_48, ls_48);
            if (!have_prev) { prv96 = cur96; prv48 = cur48; have_prev = true; }

            auto t0 = Clock::now();
            double pk_ms = 0.0, dc_ms = 0.0;
            std::vector<zeroshader::FaceBox> faces;
            float motion_pct = 0.0f;
            zeroshader::TriPlaneOutput face_out{}, mot_out{};

            if (run_face) {
                auto tp0 = Clock::now();
                zeroshader::rgb96_to_gray3(cur96.data(), gray96.data());
                zeroshader::pack_tiles_into_canvas(y_can.data(), zeroshader::CANVAS_W, zeroshader::CANVAS_H, gray96.data(), 96, 96);
                zeroshader::pack_tiles_into_canvas(u_can.data(), zeroshader::UV_W, zeroshader::UV_H, cur48.data(), 48, 48);
                zeroshader::pack_tiles_into_canvas(v_can.data(), zeroshader::UV_W, zeroshader::UV_H, cur48.data(), 48, 48);
                auto tp1 = Clock::now();
                dec.infer(y_can.data(), u_can.data(), v_can.data(), face_model, face_out);
                auto tp2 = Clock::now();
                pk_ms += std::chrono::duration<double, std::milli>(tp1 - tp0).count();
                dc_ms += std::chrono::duration<double, std::milli>(tp2 - tp1).count();

                if (cfg.verify_bitexact && !verified && dec.is_hardware()) {
                    zeroshader::PersistentDecoder cpu_dec("cpu");
                    zeroshader::TriPlaneOutput cpu_out{};
                    cpu_dec.infer(y_can.data(), u_can.data(), v_can.data(), face_model, cpu_out);
                    int diffs = 0;
                    const uint8_t* a = reinterpret_cast<const uint8_t*>(&face_out);
                    const uint8_t* b = reinterpret_cast<const uint8_t*>(&cpu_out);
                    for (size_t i = 0; i < sizeof(face_out); ++i) diffs += (a[i] != b[i]);
                    std::printf("[verify] %s vs CPU FFmpeg: %d / %zu byte diffs\n",
                                dec.active_backend().c_str(), diffs, sizeof(face_out));
                    if (diffs != 0) throw std::runtime_error("BIT-EXACT VERIFICATION FAILED");
                    verified = true;
                }
            }

            if (run_motion) {
                auto tp0 = Clock::now();
                zeroshader::pack_tiles_into_canvas(y_can.data(), zeroshader::CANVAS_W, zeroshader::CANVAS_H, cur96.data(), 96, 96, prv96.data());
                zeroshader::pack_tiles_into_canvas(u_can.data(), zeroshader::UV_W, zeroshader::UV_H, cur48.data(), 48, 48, prv48.data());
                zeroshader::pack_tiles_into_canvas(v_can.data(), zeroshader::UV_W, zeroshader::UV_H, cur48.data(), 48, 48, prv48.data());
                auto tp1 = Clock::now();
                dec.infer(y_can.data(), u_can.data(), v_can.data(), motion_model, mot_out);
                auto tp2 = Clock::now();
                pk_ms += std::chrono::duration<double, std::milli>(tp1 - tp0).count();
                dc_ms += std::chrono::duration<double, std::milli>(tp2 - tp1).count();
            }

            auto t_post0 = Clock::now();
            if (run_face) faces = zeroshader::decode_3part_faces(face_out, cfg.peak_thresh, 65, 0.25f);
            if (run_motion) motion_pct = zeroshader::compute_motion_pct(mot_out, 60);
            auto t_post1 = Clock::now();
            double po_ms = std::chrono::duration<double, std::milli>(t_post1 - t_post0).count();
            total_faces_found += static_cast<int>(faces.size());

            const uint8_t* frame_to_write = rgb_full.data();
            if (cfg.effect == "boxes") {
                if (run_motion) zeroshader::apply_motion_tint_rgb24(rgb_full.data(), vw, vh, mot_out, 60);
                for (const auto& f : faces) {
                    zeroshader::draw_rect_rgb24(rgb_full.data(), vw, vh,
                        static_cast<int>(f.x * vw), static_cast<int>(f.y * vh),
                        static_cast<int>((f.x + f.w) * vw), static_cast<int>((f.y + f.h) * vh),
                        40, 255, 80, 3);
                }
            } else if (cfg.effect == "blur") {
                zeroshader::apply_face_blur_rgb24(rgb_full.data(), vw, vh, faces, 14);
            } else if (cfg.effect == "autoframe") {
                autoframer.update_and_render(rgb_full.data(), rgb_out.data(), vw, vh, faces);
                frame_to_write = rgb_out.data();
            }

            if (vcam) vcam->write_rgb24(frame_to_write);
            if (out_pipe) std::fwrite(frame_to_write, 1, rgb_full.size(), out_pipe);

            if (json_fs.is_open() || jsock || !cfg.state_file.empty()) {
                std::string line = zeroshader::format_telemetry_json(
                    processed, vw, vh, dc_ms, motion_pct, dec.active_backend(), faces);
                if (json_fs.is_open()) json_fs << line;
                if (jsock) jsock->broadcast(line);
                if (!cfg.state_file.empty()) zeroshader::write_state_file_atomic(cfg.state_file, line);
            }

            auto t_end = Clock::now();
            if (lat_tot_ms.size() < MAX_LAT_SAMPLES) {
                lat_pack_ms.push_back(pk_ms);
                lat_dec_ms.push_back(dc_ms);
                lat_post_ms.push_back(po_ms);
                lat_tot_ms.push_back(std::chrono::duration<double, std::milli>(t_end - t0).count());
            }

            prv96 = cur96;
            prv48 = cur48;
            ++frame_idx;
            ++processed;

            if (frame_period > Clock::duration::zero() && !g_stop.load()) {
                next_frame_tp += frame_period;
                auto now = Clock::now();
                if (next_frame_tp > now) std::this_thread::sleep_until(next_frame_tp);
                else if (now - next_frame_tp > frame_period * 4) next_frame_tp = now;
            }
        };

        while (!g_stop.load() && (unlimited || processed < cfg.max_frames)) {
            int ret = av_read_frame(fmt, pkt);
            if (ret >= 0) {
                if (pkt->stream_index == vidx) {
                    avcodec_send_packet(in_ctx, pkt);
                    while (!g_stop.load() && avcodec_receive_frame(in_ctx, frm) == 0 && (unlimited || processed < cfg.max_frames)) {
                        process_frame();
                    }
                }
                av_packet_unref(pkt);
            } else if (cfg.loop && !g_stop.load()) {
                av_seek_frame(fmt, vidx, 0, AVSEEK_FLAG_BACKWARD);
                avcodec_flush_buffers(in_ctx);
                frame_idx = 0;
                have_prev = false;
            } else {
                break;
            }
        }

        jsock.reset();
        vcam.reset();
        if (out_pipe) {
#ifdef _WIN32
            _pclose(out_pipe);
#else
            pclose(out_pipe);
#endif
        }
        av_frame_free(&frm);
        av_packet_free(&pkt);
        sws_freeContext(sws_full); sws_freeContext(sws_96); sws_freeContext(sws_48);
        avcodec_free_context(&in_ctx);
        avformat_close_input(&fmt);

        auto mean_of = [](const std::vector<double>& v) {
            if (v.size() <= 1) return v.empty() ? 0.0 : v[0];
            return std::accumulate(v.begin() + 1, v.end(), 0.0) / static_cast<double>(v.size() - 1);
        };
        auto p95_of = [](std::vector<double> v) {
            if (v.size() <= 1) return v.empty() ? 0.0 : v[0];
            std::sort(v.begin() + 1, v.end());
            return v[1 + static_cast<size_t>(0.95 * static_cast<double>(v.size() - 2))];
        };

        double m_pack = mean_of(lat_pack_ms);
        double m_dec = mean_of(lat_dec_ms);
        double m_post = mean_of(lat_post_ms);
        double m_tot = mean_of(lat_tot_ms);
        std::printf("[bench] backend=%s | frames=%d | faces=%d | flushes=%d | pack=%.2fms | decode=%.2fms (p95=%.2fms) | post=%.2fms | total=%.2fms -> %.1f FPS (decode-only: %.1f FPS)\n",
                    dec.active_backend().c_str(), processed, total_faces_found, dec.flush_count(),
                    m_pack, m_dec, p95_of(lat_dec_ms), m_post, m_tot,
                    1000.0 / std::max(0.01, m_tot), 1000.0 / std::max(0.01, m_dec));
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "ERROR: %s\n", e.what());
        return 1;
    }
}
