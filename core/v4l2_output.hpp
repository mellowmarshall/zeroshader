#pragma once
// ZeroShader: Native Linux V4L2 virtual camera writer (v4l2loopback, YUYV 4:2:2).
// Compiles cleanly on non-Linux hosts with a clear runtime message.

#include <algorithm>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <vector>

#if defined(__linux__)
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <sys/ioctl.h>
#include <unistd.h>
#endif

namespace zeroshader {

class V4L2VirtualCam {
public:
    V4L2VirtualCam(const std::string& device, int width, int height)
#if defined(__linux__)
        : width_(width), height_(height)
#endif
    {
#if defined(__linux__)
        if ((width_ % 2) != 0) throw std::runtime_error("V4L2 YUYV requires even width");
        fd_ = ::open(device.c_str(), O_RDWR);
        if (fd_ < 0) {
            throw std::runtime_error("Cannot open V4L2 device " + device + ": " + std::strerror(errno));
        }

        v4l2_format fmt{};
        fmt.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
        fmt.fmt.pix.width = static_cast<uint32_t>(width_);
        fmt.fmt.pix.height = static_cast<uint32_t>(height_);
        fmt.fmt.pix.pixelformat = V4L2_PIX_FMT_YUYV;
        fmt.fmt.pix.field = V4L2_FIELD_NONE;
        fmt.fmt.pix.bytesperline = static_cast<uint32_t>(width_ * 2);
        fmt.fmt.pix.sizeimage = static_cast<uint32_t>(width_ * height_ * 2);
        fmt.fmt.pix.colorspace = V4L2_COLORSPACE_SMPTE170M;

        if (::ioctl(fd_, VIDIOC_S_FMT, &fmt) < 0) {
            ::close(fd_);
            fd_ = -1;
            throw std::runtime_error("VIDIOC_S_FMT failed on " + device + ": " + std::strerror(errno));
        }
        yuyv_.resize(static_cast<size_t>(width_) * static_cast<size_t>(height_) * 2);
#else
        (void)device;
        (void)width;
        (void)height;
        throw std::runtime_error("V4L2 virtual camera output is only supported on Linux (use the OBS plugin on macOS/Windows)");
#endif
    }

    ~V4L2VirtualCam() {
#if defined(__linux__)
        if (fd_ >= 0) ::close(fd_);
#endif
    }

    V4L2VirtualCam(const V4L2VirtualCam&) = delete;
    V4L2VirtualCam& operator=(const V4L2VirtualCam&) = delete;

    void write_rgb24(const uint8_t* rgb) {
#if defined(__linux__)
        uint8_t* dst = yuyv_.data();
        const int n_pairs = (width_ * height_) / 2;
        for (int i = 0; i < n_pairs; ++i) {
            const uint8_t* p0 = rgb + i * 6;
            const uint8_t* p1 = p0 + 3;
            int r0 = p0[0], g0 = p0[1], b0 = p0[2];
            int r1 = p1[0], g1 = p1[1], b1 = p1[2];

            int y0 = ((66 * r0 + 129 * g0 + 25 * b0 + 128) >> 8) + 16;
            int y1 = ((66 * r1 + 129 * g1 + 25 * b1 + 128) >> 8) + 16;
            int rm = (r0 + r1) >> 1;
            int gm = (g0 + g1) >> 1;
            int bm = (b0 + b1) >> 1;
            int u = ((-38 * rm - 74 * gm + 112 * bm + 128) >> 8) + 128;
            int v = ((112 * rm - 94 * gm - 18 * bm + 128) >> 8) + 128;

            dst[0] = static_cast<uint8_t>(std::clamp(y0, 0, 255));
            dst[1] = static_cast<uint8_t>(std::clamp(u, 0, 255));
            dst[2] = static_cast<uint8_t>(std::clamp(y1, 0, 255));
            dst[3] = static_cast<uint8_t>(std::clamp(v, 0, 255));
            dst += 4;
        }
        ssize_t n = ::write(fd_, yuyv_.data(), yuyv_.size());
        if (n < 0 || static_cast<size_t>(n) != yuyv_.size()) {
            throw std::runtime_error("V4L2 write failed: " + std::string(std::strerror(errno)));
        }
#else
        (void)rgb;
#endif
    }

private:
#if defined(__linux__)
    int fd_ = -1;
    int width_ = 0;
    int height_ = 0;
    std::vector<uint8_t> yuyv_;
#endif
};

}  // namespace zeroshader
