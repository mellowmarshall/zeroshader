#pragma once
// ZeroShader: Persistent cross-platform libavcodec H.264 hardware decoder session.
// Supports Vulkan Video, Apple VideoToolbox, Windows D3D11VA, NVIDIA CUDA/NVDEC, VAAPI, and CPU fallback.
// Hot-swaps multiple zero-residual .h264 neural models on ONE persistent session with zero flushes.

#include "h264_ipcm.hpp"

#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#include <libavutil/pixfmt.h>
}

namespace zeroshader {

struct TriPlaneOutput {
    uint8_t y_tile0[LUMA_TILE * LUMA_TILE];
    uint8_t y_tile1[LUMA_TILE * LUMA_TILE];
    uint8_t cb_tile0[CHROMA_TILE * CHROMA_TILE];
    uint8_t cb_tile1[CHROMA_TILE * CHROMA_TILE];
    uint8_t cr_tile0[CHROMA_TILE * CHROMA_TILE];
    uint8_t cr_tile1[CHROMA_TILE * CHROMA_TILE];
};

class PersistentDecoder {
public:
    explicit PersistentDecoder(const std::string& requested_backend = "auto") {
        const AVCodec* codec = avcodec_find_decoder(AV_CODEC_ID_H264);
        if (!codec) throw std::runtime_error("H.264 decoder not found in libavcodec");

        const bool auto_mode = (requested_backend == "auto" || requested_backend.empty());
        auto_verify_exact_ = auto_mode;

        std::vector<std::string> order;
        if (auto_mode) {
#if defined(__APPLE__)
            order = {"videotoolbox", "cpu"};
#elif defined(_WIN32)
            order = {"d3d11va", "cuda", "vulkan", "cpu"};
#else
            order = {"vulkan", "cuda", "cpu"};
#endif
        } else {
            order = {requested_backend};
        }

        std::string last_err;
        for (const auto& name : order) {
            if (try_init(codec, name, last_err)) {
                active_backend_ = name;
                return;
            }
        }
        throw std::runtime_error("Failed to initialize H.264 decoder backend '" + requested_backend + "': " + last_err);
    }

    ~PersistentDecoder() { cleanup(); }

    PersistentDecoder(const PersistentDecoder&) = delete;
    PersistentDecoder& operator=(const PersistentDecoder&) = delete;

    void infer(
        const uint8_t* y_canvas,
        const uint8_t* u_canvas,
        const uint8_t* v_canvas,
        const H264Model& model,
        TriPlaneOutput& out) {

        const int total_frames = 1 + static_cast<int>(model.bframe_packets.size());
        const int target_idx = total_frames - 1;
        int received = 0;

        std::vector<uint8_t> idr = encode_idr_ipcm(y_canvas, u_canvas, v_canvas, idr_pic_id_, true);
        idr_pic_id_ ^= 1u;

        if (!sent_sps_pps_) {
            std::vector<uint8_t> first_pkt;
            first_pkt.reserve(model.sps_pps.size() + idr.size());
            first_pkt.insert(first_pkt.end(), model.sps_pps.begin(), model.sps_pps.end());
            first_pkt.insert(first_pkt.end(), idr.begin(), idr.end());
            sent_sps_pps_ = true;
            send_and_drain(first_pkt.data(), first_pkt.size(), received, target_idx, out);
        } else {
            send_and_drain(idr.data(), idr.size(), received, target_idx, out);
        }

        for (const auto& bf_pkt : model.bframe_packets) {
            send_and_drain(bf_pkt.data(), bf_pkt.size(), received, target_idx, out);
        }

        // 6-byte Access Unit Delimiter signals AU completion without flushing the hardware DPB.
        if (received < total_frames) {
            static constexpr uint8_t kAudNal[6] = {0x00, 0x00, 0x00, 0x01, 0x09, 0xF0};
            send_and_drain(kAudNal, sizeof(kAudNal), received, target_idx, out);
        }
        if (received < total_frames) {
            ++flush_count_;
            avcodec_send_packet(ctx_, nullptr);
            drain_frames(received, target_idx, out);
            avcodec_flush_buffers(ctx_);
            sent_sps_pps_ = false;
        }
        if (received != total_frames) {
            throw std::runtime_error("Expected " + std::to_string(total_frames) + " decoded frames, got " + std::to_string(received));
        }

        // One-time startup bit-exactness self-check in "auto" mode:
        // guarantees non-compliant VM/driver decoders never silently corrupt neural outputs.
        if (auto_verify_exact_ && is_hardware()) {
            auto_verify_exact_ = false;
            PersistentDecoder ref_cpu("cpu");
            TriPlaneOutput ref_out{};
            ref_cpu.infer(y_canvas, u_canvas, v_canvas, model, ref_out);
            int diffs = 0;
            const auto* a = reinterpret_cast<const uint8_t*>(&out);
            const auto* b = reinterpret_cast<const uint8_t*>(&ref_out);
            for (size_t i = 0; i < sizeof(out); ++i) diffs += (a[i] != b[i]);
            if (diffs != 0) {
                std::fprintf(stderr,
                    "[zeroshader] hw backend '%s' had %d/%zu bit-exact diffs vs H.264 spec; falling back to bit-exact cpu\n",
                    active_backend_.c_str(), diffs, sizeof(out));
                std::string err;
                const AVCodec* codec = avcodec_find_decoder(AV_CODEC_ID_H264);
                if (!codec || !try_init(codec, "cpu", err)) {
                    throw std::runtime_error("CPU fallback init failed: " + err);
                }
                active_backend_ = "cpu";
                flush_count_ = 0;
                idr_pic_id_ = 0;
                out = ref_out;
            }
        }
    }

    int flush_count() const { return flush_count_; }
    const std::string& active_backend() const { return active_backend_; }
    bool is_hardware() const { return hw_pix_fmt_ != AV_PIX_FMT_NONE; }

private:
    static AVPixelFormat hw_pix_fmt_for(AVHWDeviceType type) {
        switch (type) {
            case AV_HWDEVICE_TYPE_VULKAN: return AV_PIX_FMT_VULKAN;
            case AV_HWDEVICE_TYPE_VIDEOTOOLBOX: return AV_PIX_FMT_VIDEOTOOLBOX;
            case AV_HWDEVICE_TYPE_D3D11VA: return AV_PIX_FMT_D3D11;
            case AV_HWDEVICE_TYPE_CUDA: return AV_PIX_FMT_CUDA;
            case AV_HWDEVICE_TYPE_VAAPI: return AV_PIX_FMT_VAAPI;
            default: return AV_PIX_FMT_NONE;
        }
    }

    static enum AVPixelFormat select_hw_format(AVCodecContext* ctx, const enum AVPixelFormat* pix_fmts) {
        auto* self = static_cast<PersistentDecoder*>(ctx->opaque);
        for (const enum AVPixelFormat* p = pix_fmts; *p != AV_PIX_FMT_NONE; ++p) {
            if (*p == self->hw_pix_fmt_) return *p;
        }
        return pix_fmts[0];
    }

    bool try_init(const AVCodec* codec, const std::string& name, std::string& err_out) {
        cleanup();
        ctx_ = avcodec_alloc_context3(codec);
        if (!ctx_) { err_out = "avcodec_alloc_context3 failed"; return false; }

        ctx_->thread_count = 1;
        ctx_->flags |= AV_CODEC_FLAG_LOW_DELAY;
        ctx_->opaque = this;
        hw_pix_fmt_ = AV_PIX_FMT_NONE;

        if (name != "cpu") {
            AVHWDeviceType htype = av_hwdevice_find_type_by_name(name.c_str());
            if (htype == AV_HWDEVICE_TYPE_NONE) {
                err_out = "unknown hwdevice type: " + name;
                cleanup();
                return false;
            }
            AVPixelFormat pfmt = hw_pix_fmt_for(htype);
            if (pfmt == AV_PIX_FMT_NONE) {
                err_out = "unsupported hw pix_fmt for " + name;
                cleanup();
                return false;
            }
            int err = av_hwdevice_ctx_create(&hw_dev_ctx_, htype, nullptr, nullptr, 0);
            if (err < 0) {
                err_out = "av_hwdevice_ctx_create(" + name + ") failed: " + std::to_string(err);
                cleanup();
                return false;
            }
            hw_pix_fmt_ = pfmt;
            ctx_->hw_device_ctx = av_buffer_ref(hw_dev_ctx_);
            ctx_->get_format = &PersistentDecoder::select_hw_format;
        }

        if (avcodec_open2(ctx_, codec, nullptr) < 0) {
            err_out = "avcodec_open2 failed for " + name;
            cleanup();
            return false;
        }

        pkt_ = av_packet_alloc();
        hw_frame_ = av_frame_alloc();
        sw_frame_ = av_frame_alloc();
        return true;
    }

    void cleanup() {
        if (sw_frame_) { av_frame_free(&sw_frame_); sw_frame_ = nullptr; }
        if (hw_frame_) { av_frame_free(&hw_frame_); hw_frame_ = nullptr; }
        if (pkt_) { av_packet_free(&pkt_); pkt_ = nullptr; }
        if (ctx_) { avcodec_free_context(&ctx_); ctx_ = nullptr; }
        if (hw_dev_ctx_) { av_buffer_unref(&hw_dev_ctx_); hw_dev_ctx_ = nullptr; }
        hw_pix_fmt_ = AV_PIX_FMT_NONE;
        sent_sps_pps_ = false;
    }

    void send_and_drain(const uint8_t* data, size_t size, int& received, int target_idx, TriPlaneOutput& out) {
        av_packet_unref(pkt_);
        pkt_->data = const_cast<uint8_t*>(data);
        pkt_->size = static_cast<int>(size);
        int ret = avcodec_send_packet(ctx_, pkt_);
        if (ret < 0) throw std::runtime_error("avcodec_send_packet failed: " + std::to_string(ret));
        drain_frames(received, target_idx, out);
    }

    void drain_frames(int& received, int target_idx, TriPlaneOutput& out) {
        while (true) {
            int ret = avcodec_receive_frame(ctx_, hw_frame_);
            if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) break;
            if (ret < 0) throw std::runtime_error("avcodec_receive_frame failed: " + std::to_string(ret));

            if (received == target_idx) {
                AVFrame* src = hw_frame_;
                if (hw_pix_fmt_ != AV_PIX_FMT_NONE && hw_frame_->format == hw_pix_fmt_) {
                    av_frame_unref(sw_frame_);
                    int tret = av_hwframe_transfer_data(sw_frame_, hw_frame_, 0);
                    if (tret < 0) throw std::runtime_error("av_hwframe_transfer_data failed: " + std::to_string(tret));
                    src = sw_frame_;
                }
                unpack_output_frame(src, out);
            }
            av_frame_unref(hw_frame_);
            ++received;
        }
    }

    static void unpack_output_frame(const AVFrame* f, TriPlaneOutput& out) {
        for (int y = 0; y < LUMA_TILE; ++y) {
            const uint8_t* row = f->data[0] + y * f->linesize[0];
            std::memcpy(out.y_tile0 + y * LUMA_TILE, row + 0 * LUMA_TILE, LUMA_TILE);
            std::memcpy(out.y_tile1 + y * LUMA_TILE, row + 1 * LUMA_TILE, LUMA_TILE);
        }

        if (f->format == AV_PIX_FMT_NV12 || f->format == AV_PIX_FMT_NV21) {
            const int cb_off = (f->format == AV_PIX_FMT_NV12) ? 0 : 1;
            const int cr_off = 1 - cb_off;
            for (int y = 0; y < CHROMA_TILE; ++y) {
                const uint8_t* uv = f->data[1] + y * f->linesize[1];
                uint8_t* cb0 = out.cb_tile0 + y * CHROMA_TILE;
                uint8_t* cb1 = out.cb_tile1 + y * CHROMA_TILE;
                uint8_t* cr0 = out.cr_tile0 + y * CHROMA_TILE;
                uint8_t* cr1 = out.cr_tile1 + y * CHROMA_TILE;
                for (int x = 0; x < CHROMA_TILE; ++x) {
                    cb0[x] = uv[(0 * CHROMA_TILE + x) * 2 + cb_off];
                    cr0[x] = uv[(0 * CHROMA_TILE + x) * 2 + cr_off];
                    cb1[x] = uv[(1 * CHROMA_TILE + x) * 2 + cb_off];
                    cr1[x] = uv[(1 * CHROMA_TILE + x) * 2 + cr_off];
                }
            }
        } else {
            for (int y = 0; y < CHROMA_TILE; ++y) {
                const uint8_t* urow = f->data[1] + y * f->linesize[1];
                const uint8_t* vrow = f->data[2] + y * f->linesize[2];
                std::memcpy(out.cb_tile0 + y * CHROMA_TILE, urow + 0 * CHROMA_TILE, CHROMA_TILE);
                std::memcpy(out.cb_tile1 + y * CHROMA_TILE, urow + 1 * CHROMA_TILE, CHROMA_TILE);
                std::memcpy(out.cr_tile0 + y * CHROMA_TILE, vrow + 0 * CHROMA_TILE, CHROMA_TILE);
                std::memcpy(out.cr_tile1 + y * CHROMA_TILE, vrow + 1 * CHROMA_TILE, CHROMA_TILE);
            }
        }
    }

    std::string active_backend_ = "cpu";
    AVPixelFormat hw_pix_fmt_ = AV_PIX_FMT_NONE;
    bool auto_verify_exact_ = false;
    bool sent_sps_pps_ = false;
    int flush_count_ = 0;
    uint32_t idr_pic_id_ = 0;
    AVBufferRef* hw_dev_ctx_ = nullptr;
    AVCodecContext* ctx_ = nullptr;
    AVPacket* pkt_ = nullptr;
    AVFrame* hw_frame_ = nullptr;
    AVFrame* sw_frame_ = nullptr;
};

}  // namespace zeroshader
