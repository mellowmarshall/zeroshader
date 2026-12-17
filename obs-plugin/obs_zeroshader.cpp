// ZeroShader OBS Studio Async Video Filter Plugin (obs-zeroshader)
// Runs real-time face & motion CV on the hardware H.264 video decoder ASIC (0% GPU shaders).
// Attach to any Webcam (V4L2 / DirectShow / AVFoundation) or Media Source in OBS Studio.

#include "cv_postproc.hpp"
#include "decoder_session.hpp"
#include "h264_ipcm.hpp"

#include <obs-module.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

extern "C" {
#include <libavutil/pixfmt.h>
#include <libswscale/swscale.h>
}

#ifndef ZEROSHADER_VERSION
#define ZEROSHADER_VERSION "0.2.0"
#endif

OBS_DECLARE_MODULE()
OBS_MODULE_AUTHOR("ZeroShader")

namespace {

constexpr const char* kPropMode = "mode";
constexpr const char* kPropEffect = "effect";
constexpr const char* kPropBackend = "backend";
constexpr const char* kPropThresh = "peak_thresh";
constexpr const char* kPropEmitState = "emit_state";
constexpr const char* kPropStatePath = "state_path";

AVPixelFormat obs_to_av_pixfmt(enum video_format fmt) {
    switch (fmt) {
        case VIDEO_FORMAT_I420: return AV_PIX_FMT_YUV420P;
        case VIDEO_FORMAT_NV12: return AV_PIX_FMT_NV12;
        case VIDEO_FORMAT_YVYU: return AV_PIX_FMT_YVYU422;
        case VIDEO_FORMAT_YUY2: return AV_PIX_FMT_YUYV422;
        case VIDEO_FORMAT_UYVY: return AV_PIX_FMT_UYVY422;
        case VIDEO_FORMAT_RGBA: return AV_PIX_FMT_RGBA;
        case VIDEO_FORMAT_BGRA: return AV_PIX_FMT_BGRA;
        case VIDEO_FORMAT_BGRX: return AV_PIX_FMT_BGR0;
        case VIDEO_FORMAT_I422: return AV_PIX_FMT_YUV422P;
        case VIDEO_FORMAT_I444: return AV_PIX_FMT_YUV444P;
        case VIDEO_FORMAT_Y800: return AV_PIX_FMT_GRAY8;
        default: return AV_PIX_FMT_NONE;
    }
}

void flip_rgb24_vertical(uint8_t* buf, int w, int h) {
    const size_t stride = static_cast<size_t>(w) * 3;
    for (int y = 0; y < h / 2; ++y) {
        uint8_t* top = buf + static_cast<size_t>(y) * stride;
        uint8_t* bot = buf + static_cast<size_t>(h - 1 - y) * stride;
        std::swap_ranges(top, top + stride, bot);
    }
}

std::string default_state_path() {
    std::error_code ec;
    auto tmp = std::filesystem::temp_directory_path(ec);
    if (ec || tmp.empty()) return "zeroshader_state.json";
    return (tmp / "zeroshader_state.json").string();
}

std::string find_plugin_model(const char* rel_path, const char* filename) {
    char* mod_path = obs_module_file(rel_path);
    std::string out = mod_path ? mod_path : "";
    if (mod_path) bfree(mod_path);
    if (!out.empty()) return out;
    return zeroshader::resolve_model_path("", filename);
}

struct ZeroShaderFilter {
    obs_source_t* context = nullptr;
    std::mutex mtx;

    std::string mode = "face";
    std::string effect = "autoframe";
    std::string backend_req = "auto";
    int peak_thresh = 115;
    bool emit_state = true;
    std::string state_path = default_state_path();

    std::unique_ptr<zeroshader::PersistentDecoder> dec;
    zeroshader::H264Model face_model;
    zeroshader::H264Model motion_model;
    bool models_loaded = false;
    bool models_failed = false;
    bool decoder_failed = false;

    SwsContext* sws_full = nullptr;
    SwsContext* sws_96 = nullptr;
    SwsContext* sws_48 = nullptr;
    SwsContext* sws_out = nullptr;
    int cached_w = 0;
    int cached_h = 0;
    AVPixelFormat cached_fmt = AV_PIX_FMT_NONE;

    std::vector<uint8_t> rgb_full, rgb_fx;
    std::vector<uint8_t> cur96, prv96, gray96, cur48, prv48;
    std::vector<uint8_t> y_can, u_can, v_can;
    bool have_prev = false;
    int frame_num = 0;
    zeroshader::AutoFramer autoframer;

    void free_sws() {
        if (sws_full) { sws_freeContext(sws_full); sws_full = nullptr; }
        if (sws_96) { sws_freeContext(sws_96); sws_96 = nullptr; }
        if (sws_48) { sws_freeContext(sws_48); sws_48 = nullptr; }
        if (sws_out) { sws_freeContext(sws_out); sws_out = nullptr; }
    }

    bool ensure_models() {
        if (models_loaded) return true;
        if (models_failed) return false;
        try {
            std::string fstr = find_plugin_model("models/partface_v4.h264", "partface_v4.h264");
            std::string mstr = find_plugin_model("models/triplane_v3.h264", "triplane_v3.h264");
            face_model = zeroshader::load_h264_model(fstr, "partface_v4", 2);
            motion_model = zeroshader::load_h264_model(mstr, "triplane_v3", 2);
            cur96.resize(96 * 96 * 3);
            prv96.resize(96 * 96 * 3);
            gray96.resize(96 * 96 * 3);
            cur48.resize(48 * 48 * 3);
            prv48.resize(48 * 48 * 3);
            y_can.resize(zeroshader::CANVAS_W * zeroshader::CANVAS_H);
            u_can.resize(zeroshader::UV_W * zeroshader::UV_H);
            v_can.resize(zeroshader::UV_W * zeroshader::UV_H);
            models_loaded = true;
            blog(LOG_INFO, "[zeroshader] loaded 102 KB neural bitstreams (%s, %s)", fstr.c_str(), mstr.c_str());
        } catch (const std::exception& e) {
            models_failed = true;
            blog(LOG_ERROR, "[zeroshader] model load failed: %s", e.what());
        }
        return models_loaded;
    }

    bool ensure_decoder() {
        if (dec) return true;
        if (decoder_failed) return false;
        try {
            dec = std::make_unique<zeroshader::PersistentDecoder>(backend_req);
            blog(LOG_INFO, "[zeroshader] initialized persistent H.264 decoder backend=%s", dec->active_backend().c_str());
        } catch (const std::exception& e) {
            decoder_failed = true;
            blog(LOG_ERROR, "[zeroshader] decoder init failed: %s", e.what());
        }
        return dec != nullptr;
    }

    bool ensure_scalers(int w, int h, AVPixelFormat fmt) {
        if (w == cached_w && h == cached_h && fmt == cached_fmt && sws_96 && sws_48) {
            return true;
        }
        free_sws();
        sws_96 = sws_getContext(w, h, fmt, 96, 96, AV_PIX_FMT_RGB24, SWS_AREA, nullptr, nullptr, nullptr);
        sws_48 = sws_getContext(w, h, fmt, 48, 48, AV_PIX_FMT_RGB24, SWS_AREA, nullptr, nullptr, nullptr);
        if (!sws_96 || !sws_48) {
            free_sws();
            cached_w = 0;
            cached_h = 0;
            cached_fmt = AV_PIX_FMT_NONE;
            return false;
        }
        sws_full = sws_getContext(w, h, fmt, w, h, AV_PIX_FMT_RGB24, SWS_BILINEAR, nullptr, nullptr, nullptr);
        sws_out = sws_getContext(w, h, AV_PIX_FMT_RGB24, w, h, fmt, SWS_BILINEAR, nullptr, nullptr, nullptr);
        rgb_full.resize(static_cast<size_t>(w) * h * 3);
        rgb_fx.resize(static_cast<size_t>(w) * h * 3);
        cached_w = w;
        cached_h = h;
        cached_fmt = fmt;
        have_prev = false;
        return true;
    }
};

const char* filter_get_name(void*) { return "ZeroShader H.264 CV (0% GPU Shaders)"; }

void filter_defaults(obs_data_t* s) {
    obs_data_set_default_string(s, kPropMode, "face");
    obs_data_set_default_string(s, kPropEffect, "autoframe");
    obs_data_set_default_string(s, kPropBackend, "auto");
    obs_data_set_default_int(s, kPropThresh, 115);
    obs_data_set_default_bool(s, kPropEmitState, true);
    obs_data_set_default_string(s, kPropStatePath, default_state_path().c_str());
}

obs_properties_t* filter_properties(void*) {
    obs_properties_t* props = obs_properties_create();
    obs_property_t* mode = obs_properties_add_list(props, kPropMode, "CV Mode", OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);
    obs_property_list_add_string(mode, "Face Detection (3-Part Anatomy)", "face");
    obs_property_list_add_string(mode, "Motion Mask", "motion");
    obs_property_list_add_string(mode, "Face + Motion (Hot-Swap)", "both");

    obs_property_t* fx = obs_properties_add_list(props, kPropEffect, "Video Effect", OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);
    obs_property_list_add_string(fx, "Center-Stage Auto-Frame", "autoframe");
    obs_property_list_add_string(fx, "Face Privacy Blur", "blur");
    obs_property_list_add_string(fx, "Debug Boxes + Motion Tint", "boxes");
    obs_property_list_add_string(fx, "Telemetry Only (No Overlay)", "none");

    obs_property_t* be = obs_properties_add_list(props, kPropBackend, "H.264 Decoder ASIC", OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);
    obs_property_list_add_string(be, "Auto (Best Hardware ASIC)", "auto");
    obs_property_list_add_string(be, "Vulkan Video (AMD / Intel / NVIDIA)", "vulkan");
    obs_property_list_add_string(be, "Apple VideoToolbox", "videotoolbox");
    obs_property_list_add_string(be, "Windows D3D11VA", "d3d11va");
    obs_property_list_add_string(be, "NVIDIA CUDA / NVDEC", "cuda");
    obs_property_list_add_string(be, "CPU (Bit-Exact Fallback)", "cpu");

    obs_properties_add_int_slider(props, kPropThresh, "Face Threshold", 60, 200, 1);
    obs_properties_add_bool(props, kPropEmitState, "Write Live MCP State JSON");
    obs_properties_add_text(props, kPropStatePath, "MCP State JSON Path", OBS_TEXT_DEFAULT);
    return props;
}

void filter_update(void* data, obs_data_t* s) {
    if (!data || !s) return;
    try {
        auto* f = static_cast<ZeroShaderFilter*>(data);
        std::lock_guard<std::mutex> lock(f->mtx);
        f->mode = obs_data_get_string(s, kPropMode);
        f->effect = obs_data_get_string(s, kPropEffect);
        std::string new_be = obs_data_get_string(s, kPropBackend);
        if (new_be != f->backend_req || f->decoder_failed) {
            f->backend_req = new_be;
            f->dec.reset();
            f->decoder_failed = false;
        }
        f->models_failed = false;
        f->peak_thresh = static_cast<int>(obs_data_get_int(s, kPropThresh));
        f->emit_state = obs_data_get_bool(s, kPropEmitState);
        f->state_path = obs_data_get_string(s, kPropStatePath);
    } catch (const std::exception& e) {
        blog(LOG_ERROR, "[zeroshader] filter_update error: %s", e.what());
    } catch (...) {
        blog(LOG_ERROR, "[zeroshader] filter_update unknown error");
    }
}

void* filter_create(obs_data_t* settings, obs_source_t* context) {
    try {
        auto* f = new ZeroShaderFilter();
        f->context = context;
        filter_update(f, settings);
        return f;
    } catch (const std::exception& e) {
        blog(LOG_ERROR, "[zeroshader] filter_create failed: %s", e.what());
        return nullptr;
    } catch (...) {
        blog(LOG_ERROR, "[zeroshader] filter_create unknown error");
        return nullptr;
    }
}

void filter_destroy(void* data) {
    auto* f = static_cast<ZeroShaderFilter*>(data);
    if (!f) return;
    {
        std::lock_guard<std::mutex> lock(f->mtx);
        f->free_sws();
        f->dec.reset();
    }
    delete f;
}

struct obs_source_frame* filter_video(void* data, struct obs_source_frame* frame) {
    if (!data || !frame || frame->width == 0 || frame->height == 0 || !frame->data[0]) return frame;
    try {
        auto* f = static_cast<ZeroShaderFilter*>(data);
        std::lock_guard<std::mutex> lock(f->mtx);

        AVPixelFormat avfmt = obs_to_av_pixfmt(frame->format);
        if (avfmt == AV_PIX_FMT_NONE || !f->ensure_models() || !f->ensure_decoder()) return frame;

        const int vw = static_cast<int>(frame->width);
        const int vh = static_cast<int>(frame->height);
        if (!f->ensure_scalers(vw, vh, avfmt)) return frame;

        const uint8_t* src_data[4] = {frame->data[0], frame->data[1], frame->data[2], frame->data[3]};
        int src_linesize[4] = {
            static_cast<int>(frame->linesize[0]), static_cast<int>(frame->linesize[1]),
            static_cast<int>(frame->linesize[2]), static_cast<int>(frame->linesize[3]),
        };

        uint8_t* dst_96[1] = {f->cur96.data()}; int ls_96[1] = {96 * 3};
        uint8_t* dst_48[1] = {f->cur48.data()}; int ls_48[1] = {48 * 3};
        sws_scale(f->sws_96, src_data, src_linesize, 0, vh, dst_96, ls_96);
        sws_scale(f->sws_48, src_data, src_linesize, 0, vh, dst_48, ls_48);
        if (frame->flip) {
            flip_rgb24_vertical(f->cur96.data(), 96, 96);
            flip_rgb24_vertical(f->cur48.data(), 48, 48);
        }
        if (!f->have_prev) { f->prv96 = f->cur96; f->prv48 = f->cur48; f->have_prev = true; }

        const bool run_face = (f->mode == "face" || f->mode == "both");
        const bool run_motion = (f->mode == "motion" || f->mode == "both");
        zeroshader::TriPlaneOutput face_out{}, mot_out{};
        double dec_ms = 0.0;

        auto t0 = std::chrono::steady_clock::now();
        if (run_face) {
            zeroshader::rgb96_to_gray3(f->cur96.data(), f->gray96.data());
            zeroshader::pack_tiles_into_canvas(f->y_can.data(), zeroshader::CANVAS_W, zeroshader::CANVAS_H, f->gray96.data(), 96, 96);
            zeroshader::pack_tiles_into_canvas(f->u_can.data(), zeroshader::UV_W, zeroshader::UV_H, f->cur48.data(), 48, 48);
            zeroshader::pack_tiles_into_canvas(f->v_can.data(), zeroshader::UV_W, zeroshader::UV_H, f->cur48.data(), 48, 48);
            f->dec->infer(f->y_can.data(), f->u_can.data(), f->v_can.data(), f->face_model, face_out);
        }
        if (run_motion) {
            zeroshader::pack_tiles_into_canvas(f->y_can.data(), zeroshader::CANVAS_W, zeroshader::CANVAS_H, f->cur96.data(), 96, 96, f->prv96.data());
            zeroshader::pack_tiles_into_canvas(f->u_can.data(), zeroshader::UV_W, zeroshader::UV_H, f->cur48.data(), 48, 48, f->prv48.data());
            zeroshader::pack_tiles_into_canvas(f->v_can.data(), zeroshader::UV_W, zeroshader::UV_H, f->cur48.data(), 48, 48, f->prv48.data());
            f->dec->infer(f->y_can.data(), f->u_can.data(), f->v_can.data(), f->motion_model, mot_out);
        }
        dec_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();

        std::vector<zeroshader::FaceBox> faces;
        float motion_pct = 0.0f;
        if (run_face) faces = zeroshader::decode_3part_faces(face_out, f->peak_thresh, 65, 0.25f);
        if (run_motion) motion_pct = zeroshader::compute_motion_pct(mot_out, 60);

        f->prv96 = f->cur96;
        f->prv48 = f->cur48;
        ++f->frame_num;

        if (f->emit_state && !f->state_path.empty()) {
            std::string line = zeroshader::format_telemetry_json(
                f->frame_num, vw, vh, dec_ms, motion_pct, f->dec->active_backend(), faces);
            zeroshader::write_state_file_atomic(f->state_path, line);
        }

        if (f->effect == "none" || !f->sws_full || !f->sws_out) return frame;

        uint8_t* dst_full[1] = {f->rgb_full.data()}; int ls_full[1] = {vw * 3};
        sws_scale(f->sws_full, src_data, src_linesize, 0, vh, dst_full, ls_full);
        if (frame->flip) flip_rgb24_vertical(f->rgb_full.data(), vw, vh);

        uint8_t* rendered = f->rgb_full.data();
        if (f->effect == "boxes") {
            if (run_motion) zeroshader::apply_motion_tint_rgb24(f->rgb_full.data(), vw, vh, mot_out, 60);
            for (const auto& box : faces) {
                zeroshader::draw_rect_rgb24(f->rgb_full.data(), vw, vh,
                    static_cast<int>(box.x * vw), static_cast<int>(box.y * vh),
                    static_cast<int>((box.x + box.w) * vw), static_cast<int>((box.y + box.h) * vh),
                    40, 255, 80, 3);
            }
        } else if (f->effect == "blur") {
            zeroshader::apply_face_blur_rgb24(f->rgb_full.data(), vw, vh, faces, 14);
        } else if (f->effect == "autoframe") {
            f->autoframer.update_and_render(f->rgb_full.data(), f->rgb_fx.data(), vw, vh, faces);
            rendered = f->rgb_fx.data();
        }

        if (frame->flip) flip_rgb24_vertical(rendered, vw, vh);

        // Write rendered pixels back into libobs's cached frame in place so async_cache
        // ownership, refcounting, and graphics-thread synchronization remain intact.
        const uint8_t* src_rgb[1] = {rendered}; int src_rgb_ls[1] = {vw * 3};
        uint8_t* dst_planes[4] = {frame->data[0], frame->data[1], frame->data[2], frame->data[3]};
        sws_scale(f->sws_out, src_rgb, src_rgb_ls, 0, vh, dst_planes, src_linesize);
        return frame;
    } catch (const std::exception& e) {
        blog(LOG_WARNING, "[zeroshader] filter_video error: %s", e.what());
        return frame;
    } catch (...) {
        blog(LOG_WARNING, "[zeroshader] filter_video unknown error");
        return frame;
    }
}

}  // namespace

const char* obs_module_name(void) {
    return "ZeroShader H.264 CV";
}

const char* obs_module_description(void) {
    return "Real-time face and motion computer vision on idle H.264 video decoder silicon (0% GPU shaders).";
}

bool obs_module_load(void) {
    struct obs_source_info info{};
    info.id = "zeroshader_cv_filter";
    info.type = OBS_SOURCE_TYPE_FILTER;
    info.output_flags = OBS_SOURCE_ASYNC_VIDEO;
    info.get_name = filter_get_name;
    info.create = filter_create;
    info.destroy = filter_destroy;
    info.get_defaults = filter_defaults;
    info.get_properties = filter_properties;
    info.update = filter_update;
    info.filter_video = filter_video;
    obs_register_source(&info);
    blog(LOG_INFO, "[zeroshader] plugin v%s loaded (0%% GPU shader H.264 ASIC CV)", ZEROSHADER_VERSION);
    return true;
}

void obs_module_unload(void) {
    blog(LOG_INFO, "[zeroshader] plugin unloaded");
}
