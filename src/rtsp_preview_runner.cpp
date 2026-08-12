#include "rtsp_preview_runner.h"

#include <atomic>
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <cstdlib>
#include <deque>
#include <iostream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "frame_analyzer.h"
#include "rga_filter.h"
#include "v4l2_capture.h"
#include "video_mode_runner.h"

#ifdef RgaInit
#undef RgaInit
#endif

#if defined(RK3588_HAVE_RTSP_PREVIEW)
#include "rkmppenc.h"
#include "rkrga.h"
#include "video_excavator_inferencer.h"
#include "zlm_publisher.h"
#endif

namespace {

constexpr std::uint32_t align16(std::uint32_t value) {
    return (value + 15U) & ~15U;
}

constexpr std::size_t kCameraQueueDepth = 1;
constexpr std::size_t kEncodeQueueDepth = 1;
constexpr std::size_t kInferenceQueueDepth = 2;
constexpr std::size_t kInferenceBufferCount = 3;

struct RtspPreviewOptions {
    bool enabled = false;
    std::string device = "/dev/video22";
    int width = 1280;
    int height = 720;
    int fps = 30;
    int bitrate_bps = 2 * 1024 * 1024;
    int gop = 60;
    bool rotate_180 = true;
    std::uint32_t source_format = MPP_FMT_YUV420SP_VU;
    int rtsp_port = 554;
    int http_port = 80;
    int rtc_port = 8000;
    std::string app = "live";
    std::string stream = "excavator";
    int log_interval = 60;
    int camera_buffers = 4;
    int packet_idle_ms = 0;
};

struct OverlayDebugInfo {
    std::uint64_t frame_number = 0;
    std::uint64_t capture_ms = 0;
    std::uint64_t pipeline_delay_ms = 0;
    std::uint32_t publish_fps = 0;
};

struct OverlayColorYuv {
    std::uint8_t y = 0;
    std::uint8_t u = 128;
    std::uint8_t v = 128;
};

enum class InferenceSlotState {
    Free,
    Filling,
    Ready,
    Processing,
};

struct InferenceBufferSlot {
    DebugBuffer buffer;
    InferenceSlotState state = InferenceSlotState::Free;
    int original_width = 0;
    int original_height = 0;
    std::uint64_t frame_number = 0;
};

struct InferenceTask {
    std::size_t slot_index = 0;
    std::uint64_t frame_number = 0;
};

class InferenceTaskQueue {
public:
    explicit InferenceTaskQueue(std::size_t capacity) : capacity_(capacity) {}

    bool push(const InferenceTask& task, const std::atomic<bool>& stop_requested) {
        std::unique_lock<std::mutex> lock(mutex_);
        not_full_.wait(lock, [this, &stop_requested] {
            return stopped_ || queue_.size() < capacity_ || stop_requested.load();
        });
        if (stopped_ || stop_requested.load()) {
            return false;
        }
        queue_.push_back(task);
        not_empty_.notify_one();
        return true;
    }

    bool pop(InferenceTask& task, const std::atomic<bool>& stop_requested) {
        std::unique_lock<std::mutex> lock(mutex_);
        not_empty_.wait(lock, [this, &stop_requested] {
            return stopped_ || !queue_.empty() || stop_requested.load();
        });
        if (queue_.empty()) {
            return false;
        }
        task = queue_.front();
        queue_.pop_front();
        not_full_.notify_one();
        return true;
    }

    void stop() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stopped_ = true;
        }
        not_empty_.notify_all();
        not_full_.notify_all();
    }

private:
    std::size_t capacity_;
    std::deque<InferenceTask> queue_;
    std::mutex mutex_;
    std::condition_variable not_empty_;
    std::condition_variable not_full_;
    bool stopped_ = false;
};

void set_nv12_pixel(std::uint8_t* base,
                    int width,
                    int height,
                    int stride,
                    int x,
                    int y,
                    const OverlayColorYuv& color) {
    if (base == nullptr || x < 0 || y < 0 || x >= width || y >= height) {
        return;
    }
    base[static_cast<std::size_t>(y) * static_cast<std::size_t>(stride) + static_cast<std::size_t>(x)] =
        color.y;

    const int uv_x = x & ~1;
    const int uv_y = y & ~1;
    std::uint8_t* uv_base = base + static_cast<std::size_t>(stride) * static_cast<std::size_t>(height);
    const std::size_t uv_offset =
        static_cast<std::size_t>(uv_y / 2) * static_cast<std::size_t>(stride) + static_cast<std::size_t>(uv_x);
    uv_base[uv_offset] = color.u;
    uv_base[uv_offset + 1] = color.v;
}

void draw_nv12_rect_outline(std::uint8_t* base,
                            int width,
                            int height,
                            int stride,
                            int x1,
                            int y1,
                            int x2,
                            int y2,
                            int thickness,
                            const OverlayColorYuv& color) {
    x1 = std::max(0, std::min(x1, width - 1));
    y1 = std::max(0, std::min(y1, height - 1));
    x2 = std::max(0, std::min(x2, width - 1));
    y2 = std::max(0, std::min(y2, height - 1));
    if (x1 >= x2 || y1 >= y2) {
        return;
    }

    for (int t = 0; t < thickness; ++t) {
        const int left = std::max(0, std::min(x1 + t, width - 1));
        const int right = std::max(0, std::min(x2 - t, width - 1));
        const int top = std::max(0, std::min(y1 + t, height - 1));
        const int bottom = std::max(0, std::min(y2 - t, height - 1));
        if (left >= right || top >= bottom) {
            break;
        }
        for (int x = left; x <= right; ++x) {
            set_nv12_pixel(base, width, height, stride, x, top, color);
            set_nv12_pixel(base, width, height, stride, x, bottom, color);
        }
        for (int y = top; y <= bottom; ++y) {
            set_nv12_pixel(base, width, height, stride, left, y, color);
            set_nv12_pixel(base, width, height, stride, right, y, color);
        }
    }
}

void draw_nv12_filled_bar(std::uint8_t* base,
                          int width,
                          int height,
                          int stride,
                          int bar_height,
                          const OverlayColorYuv& color) {
    if (base == nullptr) {
        return;
    }
    const int h = std::max(0, std::min(bar_height, height));
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < width; ++x) {
            set_nv12_pixel(base, width, height, stride, x, y, color);
        }
    }
}

void draw_nv12_filled_rect(std::uint8_t* base,
                           int width,
                           int height,
                           int stride,
                           int x,
                           int y,
                           int rect_width,
                           int rect_height,
                           const OverlayColorYuv& color) {
    if (base == nullptr) {
        return;
    }
    const int x0 = std::max(0, x);
    const int y0 = std::max(0, y);
    const int x1 = std::min(width, x + rect_width);
    const int y1 = std::min(height, y + rect_height);
    for (int py = y0; py < y1; ++py) {
        for (int px = x0; px < x1; ++px) {
            set_nv12_pixel(base, width, height, stride, px, py, color);
        }
    }
}

const std::uint8_t* glyph5x7(char c) {
    static constexpr std::uint8_t kSpace[7] = {0, 0, 0, 0, 0, 0, 0};
    static constexpr std::uint8_t k0[7] = {0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E};
    static constexpr std::uint8_t k1[7] = {0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E};
    static constexpr std::uint8_t k2[7] = {0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F};
    static constexpr std::uint8_t k3[7] = {0x1E, 0x01, 0x01, 0x06, 0x01, 0x01, 0x1E};
    static constexpr std::uint8_t k4[7] = {0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02};
    static constexpr std::uint8_t k5[7] = {0x1F, 0x10, 0x10, 0x1E, 0x01, 0x01, 0x1E};
    static constexpr std::uint8_t k6[7] = {0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E};
    static constexpr std::uint8_t k7[7] = {0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08};
    static constexpr std::uint8_t k8[7] = {0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E};
    static constexpr std::uint8_t k9[7] = {0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x1C};
    static constexpr std::uint8_t kF[7] = {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10};
    static constexpr std::uint8_t kT[7] = {0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04};
    static constexpr std::uint8_t kM[7] = {0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11};
    static constexpr std::uint8_t kS[7] = {0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E};
    static constexpr std::uint8_t kP[7] = {0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10};
    static constexpr std::uint8_t kD[7] = {0x1E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x1E};
    static constexpr std::uint8_t kColon[7] = {0x00, 0x04, 0x04, 0x00, 0x04, 0x04, 0x00};
    static constexpr std::uint8_t kEquals[7] = {0x00, 0x00, 0x1F, 0x00, 0x1F, 0x00, 0x00};

    switch (c) {
    case '0': return k0;
    case '1': return k1;
    case '2': return k2;
    case '3': return k3;
    case '4': return k4;
    case '5': return k5;
    case '6': return k6;
    case '7': return k7;
    case '8': return k8;
    case '9': return k9;
    case 'F': return kF;
    case 'T': return kT;
    case 'P': return kP;
    case 'D': return kD;
    case 'm': return kM;
    case 's': return kS;
    case ':': return kColon;
    case '=': return kEquals;
    case ' ': return kSpace;
    default: return kSpace;
    }
}

void draw_nv12_char(std::uint8_t* base,
                    int width,
                    int height,
                    int stride,
                    int x,
                    int y,
                    char c,
                    const OverlayColorYuv& fg,
                    const OverlayColorYuv& bg,
                    int scale) {
    const std::uint8_t* glyph = glyph5x7(c);
    for (int row = 0; row < 7; ++row) {
        for (int col = 0; col < 5; ++col) {
            const bool on = (glyph[row] >> (4 - col)) & 0x1;
            for (int dy = 0; dy < scale; ++dy) {
                for (int dx = 0; dx < scale; ++dx) {
                    set_nv12_pixel(base, width, height, stride,
                                   x + col * scale + dx,
                                   y + row * scale + dy,
                                   on ? fg : bg);
                }
            }
        }
    }
}

void draw_nv12_text(std::uint8_t* base,
                    int width,
                    int height,
                    int stride,
                    int x,
                    int y,
                    const std::string& text,
                    const OverlayColorYuv& fg,
                    const OverlayColorYuv& bg,
                    int scale) {
    int cursor_x = x;
    for (char c : text) {
        draw_nv12_char(base, width, height, stride, cursor_x, y, c, fg, bg, scale);
        cursor_x += 6 * scale;
    }
}

void draw_detection_overlay_nv12(const IO_FD_t* frame,
                                 const VideoEventResult& detection_result,
                                 const OverlayDebugInfo& debug_info) {
    if (frame == nullptr || frame->base == nullptr) {
        return;
    }

    auto* base = static_cast<std::uint8_t*>(frame->base);
    const int width = static_cast<int>(frame->width);
    const int height = static_cast<int>(frame->height);
    const int stride = static_cast<int>(frame->hor_stride);
    const OverlayColorYuv green{150, 54, 34};
    const OverlayColorYuv red{76, 85, 255};
    const OverlayColorYuv black{16, 128, 128};
    const OverlayColorYuv white{235, 128, 128};
    const OverlayColorYuv blue{41, 240, 110};
    const OverlayColorYuv status = detection_result.has_excavator ? green : red;
    const int text_scale = 3;
    const int text_height = 7 * text_scale;
    const int text_box_height = text_height * 2 + 24;
    const int bar_height = std::max(text_box_height + 4, std::min(height / 8, 96));

    // Hard marker for overlay-path verification.
    draw_nv12_filled_rect(base, width, height, stride, 0, 0, 244, 96, blue);
    draw_nv12_filled_rect(base, width, height, stride, 8, 8, 228, 80, black);

    draw_nv12_filled_bar(base, width, height, stride, bar_height, black);
    draw_nv12_filled_bar(base, width, height, stride, std::max(8, bar_height - 4), status);

    std::ostringstream line1;
    line1 << "F:" << debug_info.frame_number
          << " T:" << debug_info.capture_ms << "ms"
          << " P:" << debug_info.publish_fps
          << " D:" << debug_info.pipeline_delay_ms << "ms";
    draw_nv12_filled_bar(base, width, height, stride, std::min(bar_height, text_box_height + 12), black);
    draw_nv12_text(base, width, height, stride, 8, 8, line1.str(), white, black, text_scale);

    if (!detection_result.valid || !detection_result.has_excavator) {
        return;
    }

    const int thickness = std::max(2, std::min(width / 320, 5));
    for (const VideoDetection& detection : detection_result.detections) {
        draw_nv12_rect_outline(base, width, height, stride,
                               static_cast<int>(detection.x1),
                               static_cast<int>(detection.y1),
                               static_cast<int>(detection.x2),
                               static_cast<int>(detection.y2),
                               thickness, green);
    }
}

void rotate_detection_result_180(VideoEventResult* result, int width, int height) {
    if (result == nullptr) {
        return;
    }
    for (VideoDetection& detection : result->detections) {
        const float old_x1 = detection.x1;
        const float old_y1 = detection.y1;
        const float old_x2 = detection.x2;
        const float old_y2 = detection.y2;
        detection.x1 = static_cast<float>(width) - old_x2;
        detection.y1 = static_cast<float>(height) - old_y2;
        detection.x2 = static_cast<float>(width) - old_x1;
        detection.y2 = static_cast<float>(height) - old_y1;
    }
}

bool parse_int_arg(const char* text, int* value) {
    if (text == nullptr || value == nullptr) {
        return false;
    }
    std::stringstream stream(text);
    int parsed = 0;
    char trailing = '\0';
    if (!(stream >> parsed) || (stream >> trailing)) {
        return false;
    }
    *value = parsed;
    return true;
}

bool parse_source_format_arg(const char* text, std::uint32_t* format) {
    if (text == nullptr || format == nullptr) {
        return false;
    }
    const std::string value(text);
    if (value == "nv12" || value == "NV12") {
        *format = MPP_FMT_YUV420SP;
        return true;
    }
    if (value == "nv21" || value == "NV21") {
        *format = MPP_FMT_YUV420SP_VU;
        return true;
    }
    return false;
}

bool parse_rtsp_preview_options(int argc,
                                char** argv,
                                RtspPreviewOptions* options,
                                std::string* error) {
    if (options == nullptr) {
        return false;
    }
    for (int index = 1; index < argc; ++index) {
        const std::string arg = argv[index];
        if (arg == "--rtsp-preview") {
            options->enabled = true;
        } else if (arg == "--rtsp-device" && index + 1 < argc) {
            options->device = argv[++index];
        } else if (arg == "--rtsp-width" && index + 1 < argc) {
            if (!parse_int_arg(argv[++index], &options->width)) {
                if (error != nullptr) {
                    *error = "invalid --rtsp-width";
                }
                return false;
            }
        } else if (arg == "--rtsp-height" && index + 1 < argc) {
            if (!parse_int_arg(argv[++index], &options->height)) {
                if (error != nullptr) {
                    *error = "invalid --rtsp-height";
                }
                return false;
            }
        } else if (arg == "--rtsp-fps" && index + 1 < argc) {
            if (!parse_int_arg(argv[++index], &options->fps)) {
                if (error != nullptr) {
                    *error = "invalid --rtsp-fps";
                }
                return false;
            }
        } else if (arg == "--rtsp-bitrate" && index + 1 < argc) {
            if (!parse_int_arg(argv[++index], &options->bitrate_bps)) {
                if (error != nullptr) {
                    *error = "invalid --rtsp-bitrate";
                }
                return false;
            }
        } else if (arg == "--rtsp-gop" && index + 1 < argc) {
            if (!parse_int_arg(argv[++index], &options->gop)) {
                if (error != nullptr) {
                    *error = "invalid --rtsp-gop";
                }
                return false;
            }
        } else if (arg == "--rtsp-src-format" && index + 1 < argc) {
            if (!parse_source_format_arg(argv[++index], &options->source_format)) {
                if (error != nullptr) {
                    *error = "invalid --rtsp-src-format (need nv12 or nv21)";
                }
                return false;
            }
        } else if (arg == "--rtsp-no-rotate-180") {
            options->rotate_180 = false;
        } else if (arg == "--rtsp-rotate-180") {
            options->rotate_180 = true;
        } else if (arg == "--rtsp-port" && index + 1 < argc) {
            if (!parse_int_arg(argv[++index], &options->rtsp_port)) {
                if (error != nullptr) {
                    *error = "invalid --rtsp-port";
                }
                return false;
            }
        } else if (arg == "--rtsp-http-port" && index + 1 < argc) {
            if (!parse_int_arg(argv[++index], &options->http_port)) {
                if (error != nullptr) {
                    *error = "invalid --rtsp-http-port";
                }
                return false;
            }
        } else if (arg == "--rtsp-rtc-port" && index + 1 < argc) {
            if (!parse_int_arg(argv[++index], &options->rtc_port)) {
                if (error != nullptr) {
                    *error = "invalid --rtsp-rtc-port";
                }
                return false;
            }
        } else if (arg == "--rtsp-app" && index + 1 < argc) {
            options->app = argv[++index];
        } else if (arg == "--rtsp-stream" && index + 1 < argc) {
            options->stream = argv[++index];
        } else if (arg == "--rtsp-log-interval" && index + 1 < argc) {
            if (!parse_int_arg(argv[++index], &options->log_interval)) {
                if (error != nullptr) {
                    *error = "invalid --rtsp-log-interval";
                }
                return false;
            }
        } else if (arg == "--rtsp-camera-bufs" && index + 1 < argc) {
            if (!parse_int_arg(argv[++index], &options->camera_buffers)) {
                if (error != nullptr) {
                    *error = "invalid --rtsp-camera-bufs";
                }
                return false;
            }
        } else if (arg == "--rtsp-packet-idle-ms" && index + 1 < argc) {
            if (!parse_int_arg(argv[++index], &options->packet_idle_ms)) {
                if (error != nullptr) {
                    *error = "invalid --rtsp-packet-idle-ms";
                }
                return false;
            }
        }
    }
    return true;
}

#if defined(RK3588_HAVE_RTSP_PREVIEW)
bool push_encoder_packets(MppEncInstance* encoder,
                          ZlmPublisher* publisher,
                          std::atomic<std::uint64_t>* latest_pipeline_delay_ms,
                          bool* had_packets,
                          std::string* error) {
    if (encoder == nullptr || publisher == nullptr) {
        return false;
    }
    if (had_packets != nullptr) {
        *had_packets = false;
    }
    for (;;) {
        EncPacketView packet {};
        const int packet_status = encoder->EncoderGetPacket(&packet);
        if (packet_status == mpp_enc_packet_result::kNoPacket) {
            return true;
        }
        if (packet_status != mpp_enc_packet_result::kHasPacket) {
            if (error != nullptr) {
                *error = "EncoderGetPacket failed";
            }
            return false;
        }
        if (publisher->InputPacketChunk(packet) != 0) {
            if (error != nullptr) {
                *error = "ZlmPublisher InputPacketChunk failed";
            }
            encoder->EncoderReleasePacket(&packet);
            return false;
        }
        if (packet.pts_us >= 0 && latest_pipeline_delay_ms != nullptr) {
            const auto now_ms = static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now().time_since_epoch()).count());
            const auto pts_ms = static_cast<std::uint64_t>(packet.pts_us / 1000);
            if (now_ms >= pts_ms) {
                latest_pipeline_delay_ms->store(now_ms - pts_ms, std::memory_order_relaxed);
            }
        }
        if (had_packets != nullptr) {
            *had_packets = true;
        }
        encoder->EncoderReleasePacket(&packet);
    }
}

int run_rtsp_preview(const RtspPreviewOptions& options,
                     const VideoDetectionConfig& video_config,
                     volatile sig_atomic_t* run_flag) {
    if (run_flag == nullptr) {
        std::cerr << "[rtsp] run flag is null" << std::endl;
        return 1;
    }

    V4L2Capture camera(options.device);
    if (!camera.init(options.width, options.height, V4L2_PIX_FMT_NV12)) {
        std::cerr << "[rtsp] camera init failed: " << options.device << std::endl;
        return 1;
    }
    if (!camera.set_frame_rate(options.fps)) {
        std::cerr << "[rtsp] set_frame_rate failed" << std::endl;
        return 1;
    }
    const int requested_camera_buffers = std::max(
        2, std::min(options.camera_buffers, static_cast<int>(resource_limits::kCameraRequestBufferCount)));
    if (!camera.alloc_buffers(requested_camera_buffers)) {
        std::cerr << "[rtsp] alloc_buffers failed" << std::endl;
        return 1;
    }
    if (!camera.prepare_v4l2_dmabuf()) {
        std::cerr << "[rtsp] prepare_v4l2_dmabuf failed" << std::endl;
        return 1;
    }
    if (!camera.start_streaming()) {
        std::cerr << "[rtsp] start_streaming failed" << std::endl;
        return 1;
    }

    const int width = camera.get_width();
    const int height = camera.get_height();
    const int stride = camera.get_stride() > 0 ? camera.get_stride() : width;
    const int fps = options.fps > 0 ? options.fps : 30;
    const int bitrate_bps = options.bitrate_bps > 0 ? options.bitrate_bps : (2 * 1024 * 1024);
    const int gop = options.gop > 0 ? options.gop : (2 * fps);
    const std::uint32_t mpp_hor_stride = align16(static_cast<std::uint32_t>(stride));
    const std::uint32_t mpp_ver_stride = align16(static_cast<std::uint32_t>(height));
    const std::size_t frame_size = camera.get_sizeimage() > 0
        ? camera.get_sizeimage()
        : (static_cast<std::size_t>(mpp_hor_stride) * static_cast<std::size_t>(mpp_ver_stride) * 3U / 2U);

    std::vector<IO_FD_t> io_buffers;
    io_buffers.reserve(camera.buffers.size());
    for (std::size_t index = 0; index < camera.buffers.size(); ++index) {
        IO_FD_t io {};
        io.fd = camera.buffers[index].dbuf_fd;
        io.base = camera.buffers[index].start;
        io.size = camera.buffers[index].length;
        io.format = options.source_format;
        io.width = width;
        io.height = height;
        io.hor_stride = mpp_hor_stride;
        io.ver_stride = mpp_ver_stride;
        io.pts_us = -1;
        io.dts_us = -1;
        io_buffers.push_back(io);
    }

    std::cout << "[rtsp] mpp_input"
              << " frame_size=" << frame_size
              << " hor_stride=" << mpp_hor_stride
              << " ver_stride=" << mpp_ver_stride
              << " src_format="
              << (options.source_format == MPP_FMT_YUV420SP_VU ? "NV21" : "NV12")
              << " rotate_180=" << (options.rotate_180 ? "on" : "off")
              << std::endl;

    RgaInstance rga;
    if (rga.RgaInit() != 0) {
        std::cerr << "[rtsp] RgaInit failed" << std::endl;
        return 1;
    }

    MppEncInstance encoder;
    if (encoder.EncInit(MPP_VIDEO_CodingAVC) != MPP_OK) {
        std::cerr << "[rtsp] EncInit failed" << std::endl;
        return 1;
    }
    if (encoder.EncConfigWidthHeight(width, height, 0, 0,
                                     static_cast<uint32_t>(fps),
                                     static_cast<uint32_t>(bitrate_bps),
                                     static_cast<uint32_t>(gop)) != MPP_OK) {
        std::cerr << "[rtsp] EncConfigWidthHeight failed" << std::endl;
        return 1;
    }
    bool encoder_io_ready = false;

    ZlmPublisher publisher;
    ZlmPublishConfig publish_config {};
    publish_config.rtsp_port = static_cast<uint16_t>(options.rtsp_port);
    publish_config.http_port = static_cast<uint16_t>(options.http_port);
    publish_config.rtc_port = static_cast<uint16_t>(options.rtc_port);
    publish_config.app = options.app;
    publish_config.stream = options.stream;
    if (publisher.Init(publish_config) != 0) {
        std::cerr << "[rtsp] ZlmPublisher Init failed" << std::endl;
        return 1;
    }
    publisher.SetExpectedFps(static_cast<uint32_t>(fps));

    VideoExcavatorInferencer video_inferencer;
    bool video_inferencer_ready = false;
    std::vector<InferenceBufferSlot> inference_buffer_pool;
    RgaFilter inference_filter;
    if (video_config.enabled) {
        if (!video_inferencer.initialize(video_config)) {
            std::cerr << "[rtsp] video inferencer init failed: "
                      << video_inferencer.last_error() << std::endl;
        } else {
            inference_buffer_pool.resize(kInferenceBufferCount);
            bool alloc_ok = true;
            for (InferenceBufferSlot& slot : inference_buffer_pool) {
                if (!alloc_rgb888_dmaheap_buffer(
                        video_config.input_size, video_config.input_size, slot.buffer)) {
                    alloc_ok = false;
                    break;
                }
            }
            if (!alloc_ok) {
                std::cerr << "[rtsp] inference input buffer allocation failed" << std::endl;
                for (InferenceBufferSlot& slot : inference_buffer_pool) {
                    release_debug_dmaheap_buffer(slot.buffer);
                }
                inference_buffer_pool.clear();
            } else {
            inference_filter.set_source_format(
                options.source_format == MPP_FMT_YUV420SP_VU ? RK_FORMAT_YCrCb_420_SP
                                                             : RK_FORMAT_YCbCr_420_SP);
                video_inferencer_ready = true;
                std::cout << "[rtsp] video overlay enabled, model=" << video_config.model_path
                          << " input=" << video_config.input_size << std::endl;
            }
        }
    }

    std::cout << "[rtsp] preview started" << std::endl;
    std::cout << "[rtsp] capture=" << options.device
              << " size=" << width << "x" << height
              << " stride=" << stride
              << " fps=" << fps
              << " bitrate_bps=" << bitrate_bps
              << " gop=" << gop
              << " camera_bufs=" << requested_camera_buffers
              << " packet_idle_ms=" << options.packet_idle_ms
              << std::endl;
    std::cout << "[rtsp][debug] overlay marker build=20260616-2128" << std::endl;
    std::cout << "[rtsp] url=" << publisher.GetRtspUrl() << std::endl;
    std::cout << "[rtsp] webrtc_api=" << publisher.GetWebRtcApiUrl() << std::endl;

    struct CameraTicket {
        int frame_index = -1;
        const IO_FD_t* frame = nullptr;
        std::uint64_t frame_number = 0;
        std::uint64_t capture_ms = 0;
        std::uint64_t capture_steady_us = 0;
    };
    struct EncodeTask {
        const IO_FD_t* encode_frame = nullptr;
        const IO_FD_t* converted_frame = nullptr;
        std::uint64_t frame_number = 0;
        std::uint64_t capture_ms = 0;
        std::uint64_t capture_steady_us = 0;
    };

    std::mutex camera_queue_mutex;
    std::condition_variable camera_queue_cv;
    std::deque<CameraTicket> camera_queue;

    std::mutex encode_queue_mutex;
    std::condition_variable encode_queue_cv;
    std::deque<EncodeTask> encode_queue;

    InferenceTaskQueue inference_queue(kInferenceQueueDepth);
    std::mutex inference_pool_mutex;
    std::mutex latest_detection_mutex;
    VideoEventResult latest_detection_result;

    std::mutex error_mutex;
    std::string fatal_error;
    std::atomic<bool> stop_requested{false};
    std::atomic<bool> capture_done{false};
    std::atomic<bool> rga_done{false};
    std::atomic<bool> encode_done{false};
    std::atomic<bool> inference_done{false};
    std::atomic<bool> publisher_ready{false};
    std::atomic<bool> extra_info_sent{false};
    std::atomic<std::size_t> captured_frames{0};
    std::atomic<std::size_t> dropped_camera_frames{0};
    std::atomic<std::size_t> dropped_encode_frames{0};
    std::atomic<std::size_t> encoded_frames{0};
    std::atomic<std::size_t> published_packets{0};
    std::atomic<std::uint64_t> latest_pipeline_delay_ms{0};
    std::atomic<std::uint32_t> latest_publish_fps{0};

    auto request_stop = [&]() {
        stop_requested.store(true);
        camera_queue_cv.notify_all();
        encode_queue_cv.notify_all();
        inference_queue.stop();
    };
    auto set_fatal_error = [&](const std::string& message) {
        {
            std::lock_guard<std::mutex> lock(error_mutex);
            if (fatal_error.empty()) {
                fatal_error = message;
            }
        }
        request_stop();
    };
    auto recycle_encode_task = [&](const EncodeTask& task) {
        if (task.encode_frame != nullptr) {
            if (rga.QueueOutputToRecycle(task.encode_frame) != 0) {
                std::cerr << "[rtsp] failed to recycle encode frame" << std::endl;
            }
        }
        if (task.converted_frame != nullptr && task.converted_frame != task.encode_frame) {
            if (rga.QueueOutputToRecycle(task.converted_frame) != 0) {
                std::cerr << "[rtsp] failed to recycle converted frame" << std::endl;
            }
        }
    };
    const auto overlay_started_at = std::chrono::steady_clock::now();
    auto acquire_inference_slot = [&](std::uint64_t frame_number) -> int {
        std::lock_guard<std::mutex> lock(inference_pool_mutex);
        for (std::size_t index = 0; index < inference_buffer_pool.size(); ++index) {
            InferenceBufferSlot& slot = inference_buffer_pool[index];
            if (slot.state == InferenceSlotState::Free) {
                slot.state = InferenceSlotState::Filling;
                slot.frame_number = frame_number;
                return static_cast<int>(index);
            }
        }

        std::size_t oldest_ready_index = inference_buffer_pool.size();
        std::uint64_t oldest_frame = 0;
        bool found = false;
        for (std::size_t index = 0; index < inference_buffer_pool.size(); ++index) {
            InferenceBufferSlot& slot = inference_buffer_pool[index];
            if (slot.state != InferenceSlotState::Ready) {
                continue;
            }
            if (!found || slot.frame_number < oldest_frame) {
                oldest_frame = slot.frame_number;
                oldest_ready_index = index;
                found = true;
            }
        }
        if (!found) {
            return -1;
        }
        InferenceBufferSlot& slot = inference_buffer_pool[oldest_ready_index];
        slot.state = InferenceSlotState::Filling;
        slot.frame_number = frame_number;
        return static_cast<int>(oldest_ready_index);
    };
    auto mark_inference_slot_ready =
        [&](std::size_t slot_index, int original_width, int original_height, std::uint64_t frame_number) {
            std::lock_guard<std::mutex> lock(inference_pool_mutex);
            if (slot_index >= inference_buffer_pool.size()) {
                return;
            }
            InferenceBufferSlot& slot = inference_buffer_pool[slot_index];
            slot.original_width = original_width;
            slot.original_height = original_height;
            slot.frame_number = frame_number;
            slot.state = InferenceSlotState::Ready;
        };
    auto release_inference_slot = [&](std::size_t slot_index, std::uint64_t frame_number) {
        std::lock_guard<std::mutex> lock(inference_pool_mutex);
        if (slot_index >= inference_buffer_pool.size()) {
            return;
        }
        InferenceBufferSlot& slot = inference_buffer_pool[slot_index];
        if (slot.frame_number != frame_number) {
            return;
        }
        slot.state = InferenceSlotState::Free;
    };

    std::thread capture_thread([&]() {
        while (!stop_requested.load() && *run_flag) {
            int frame_index = -1;
            if (!camera.get_frame(frame_index)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
                continue;
            }

            CameraTicket dropped_ticket;
            bool has_dropped_ticket = false;
            {
                std::lock_guard<std::mutex> lock(camera_queue_mutex);
                if (camera_queue.size() >= kCameraQueueDepth) {
                    dropped_ticket = camera_queue.front();
                    camera_queue.pop_front();
                    has_dropped_ticket = true;
                }
                const std::uint64_t frame_number =
                    captured_frames.fetch_add(1, std::memory_order_relaxed) + 1;
                const auto capture_tp = std::chrono::steady_clock::now();
                const std::uint64_t capture_ms = static_cast<std::uint64_t>(
                    std::chrono::duration_cast<std::chrono::milliseconds>(
                        capture_tp - overlay_started_at).count());
                const std::uint64_t capture_steady_us = static_cast<std::uint64_t>(
                    std::chrono::duration_cast<std::chrono::microseconds>(
                        capture_tp.time_since_epoch()).count());
                camera_queue.push_back(
                    CameraTicket{frame_index, &io_buffers[static_cast<std::size_t>(frame_index)],
                                 frame_number, capture_ms, capture_steady_us});
            }
            camera_queue_cv.notify_one();

            if (has_dropped_ticket) {
                dropped_camera_frames.fetch_add(1, std::memory_order_relaxed);
                if (dropped_ticket.frame_index >= 0 &&
                    !camera.back_frame(dropped_ticket.frame_index)) {
                    set_fatal_error("back_frame failed for dropped camera ticket");
                    break;
                }
            }
        }

        capture_done.store(true, std::memory_order_relaxed);
        camera_queue_cv.notify_all();
    });

    std::thread rga_thread([&]() {
        while (true) {
            CameraTicket ticket;
            {
                std::unique_lock<std::mutex> lock(camera_queue_mutex);
                camera_queue_cv.wait(lock, [&]() {
                    return !camera_queue.empty() || stop_requested.load() || capture_done.load();
                });
                if (camera_queue.empty()) {
                    if (stop_requested.load() || capture_done.load()) {
                        break;
                    }
                    continue;
                }
                ticket = camera_queue.front();
                camera_queue.pop_front();
            }

            const IO_FD_t* converted_frame = rga.Copy(ticket.frame);
            if (!camera.back_frame(ticket.frame_index)) {
                set_fatal_error("back_frame failed after RGA copy");
                break;
            }
            if (converted_frame == nullptr) {
                set_fatal_error("RGA copy failed");
                break;
            }

            const IO_FD_t* encode_frame = converted_frame;
            if (options.rotate_180) {
                encode_frame = rga.Rotate180(converted_frame);
                if (encode_frame == nullptr) {
                    recycle_encode_task(EncodeTask{nullptr, converted_frame});
                    set_fatal_error("RGA rotate180 failed");
                    break;
                }
            }

            if (video_inferencer_ready) {
                const int slot_index = acquire_inference_slot(ticket.frame_number);
                if (slot_index >= 0) {
                    InferenceBufferSlot& slot =
                        inference_buffer_pool[static_cast<std::size_t>(slot_index)];
                    if (inference_filter.prepare_for_inference(
                            ticket.frame->fd, ticket.frame->size,
                            static_cast<int>(ticket.frame->width),
                            static_cast<int>(ticket.frame->height),
                            static_cast<int>(ticket.frame->hor_stride),
                            slot.buffer.fd, slot.buffer.size,
                            video_config.input_size, video_config.input_size,
                            static_cast<int>(slot.buffer.stride),
                            video_config.bgr_input) == IM_STATUS_NOERROR) {
                        mark_inference_slot_ready(static_cast<std::size_t>(slot_index),
                                                  static_cast<int>(ticket.frame->width),
                                                  static_cast<int>(ticket.frame->height),
                                                  ticket.frame_number);
                        if (!inference_queue.push(
                                InferenceTask{static_cast<std::size_t>(slot_index), ticket.frame_number},
                                stop_requested)) {
                            release_inference_slot(static_cast<std::size_t>(slot_index),
                                                   ticket.frame_number);
                        }
                    } else {
                        release_inference_slot(static_cast<std::size_t>(slot_index),
                                               ticket.frame_number);
                    }
                }
            }

            {
                const std::uint64_t pipeline_delay_ms_snapshot =
                    latest_pipeline_delay_ms.load(std::memory_order_relaxed);
                const std::uint32_t publish_fps_snapshot =
                    latest_publish_fps.load(std::memory_order_relaxed);
                std::lock_guard<std::mutex> lock(latest_detection_mutex);
                draw_detection_overlay_nv12(
                    encode_frame,
                    latest_detection_result,
                    OverlayDebugInfo{ticket.frame_number,
                                     ticket.capture_ms,
                                     pipeline_delay_ms_snapshot,
                                     publish_fps_snapshot});
            }

            EncodeTask dropped_task;
            bool has_dropped_task = false;
            {
                std::lock_guard<std::mutex> lock(encode_queue_mutex);
                if (encode_queue.size() >= kEncodeQueueDepth) {
                    dropped_task = encode_queue.front();
                    encode_queue.pop_front();
                    has_dropped_task = true;
                }
                encode_queue.push_back(EncodeTask{encode_frame, converted_frame,
                                                  ticket.frame_number, ticket.capture_ms,
                                                  ticket.capture_steady_us});
            }
            encode_queue_cv.notify_one();

            if (has_dropped_task) {
                dropped_encode_frames.fetch_add(1, std::memory_order_relaxed);
                recycle_encode_task(dropped_task);
            }
        }

        rga_done.store(true, std::memory_order_relaxed);
        encode_queue_cv.notify_all();
    });

    std::thread inference_thread([&]() {
        InferenceTask task;
        while (inference_queue.pop(task, stop_requested)) {
            int buffer_fd = -1;
            std::size_t buffer_size = 0;
            int buffer_stride = 0;
            int original_width = 0;
            int original_height = 0;
            {
                std::lock_guard<std::mutex> lock(inference_pool_mutex);
                if (task.slot_index >= inference_buffer_pool.size()) {
                    continue;
                }
                InferenceBufferSlot& slot = inference_buffer_pool[task.slot_index];
                if (slot.state != InferenceSlotState::Ready ||
                    slot.frame_number != task.frame_number) {
                    continue;
                }
                slot.state = InferenceSlotState::Processing;
                buffer_fd = slot.buffer.fd;
                buffer_size = slot.buffer.size;
                buffer_stride = static_cast<int>(slot.buffer.stride);
                original_width = slot.original_width;
                original_height = slot.original_height;
            }

            VideoEventResult detection_result = video_inferencer.infer_from_preprocessed_fd(
                buffer_fd,
                buffer_size,
                video_config.input_size,
                video_config.input_size,
                buffer_stride,
                original_width,
                original_height,
                task.frame_number);
            if (detection_result.valid) {
                if (options.rotate_180) {
                    rotate_detection_result_180(&detection_result, original_width, original_height);
                }
                std::lock_guard<std::mutex> lock(latest_detection_mutex);
                latest_detection_result = detection_result;
            }
            release_inference_slot(task.slot_index, task.frame_number);
        }
        inference_done.store(true, std::memory_order_relaxed);
    });

    std::thread encode_thread([&]() {
        while (true) {
            EncodeTask task;
            {
                std::unique_lock<std::mutex> lock(encode_queue_mutex);
                encode_queue_cv.wait(lock, [&]() {
                    return !encode_queue.empty() || stop_requested.load() || rga_done.load();
                });
                if (encode_queue.empty()) {
                    if (stop_requested.load() || rga_done.load()) {
                        break;
                    }
                    continue;
                }
                task = encode_queue.front();
                encode_queue.pop_front();
            }

            if (!encoder_io_ready) {
                if (encoder.AllocBufferForIO(
                        rga.output_pool_, resource_limits::kRgaOutputBufferCount) != MPP_OK) {
                    recycle_encode_task(task);
                    set_fatal_error("AllocBufferForIO failed");
                    break;
                }
                encoder_io_ready = true;
                publisher_ready.store(true, std::memory_order_relaxed);
            }

            IO_FD_t encode_input = *task.encode_frame;
            encode_input.pts_us = static_cast<std::int64_t>(task.capture_steady_us);
            encode_input.dts_us = encode_input.pts_us;
            if (encoder.EncodePushFrame(&encode_input) != 0) {
                recycle_encode_task(task);
                set_fatal_error("EncodePushFrame failed");
                break;
            }
            recycle_encode_task(task);
            encoded_frames.fetch_add(1, std::memory_order_relaxed);
        }

        encode_done.store(true, std::memory_order_relaxed);
    });

    std::thread packet_thread([&]() {
        const auto packet_started_at = std::chrono::steady_clock::now();
        std::size_t published_frames_local = 0;
        while (true) {
            if (publisher_ready.load(std::memory_order_relaxed) &&
                !extra_info_sent.load(std::memory_order_relaxed)) {
                EncPacketView extra_info {};
                if (encoder.EncoderGetExtraInfoPacket(&extra_info) == 0 &&
                    extra_info.handle != nullptr) {
                    if (publisher.InputPacketChunk(extra_info) != 0) {
                        encoder.EncoderReleasePacket(&extra_info);
                        set_fatal_error("failed to publish H264 extra info");
                        break;
                    }
                    encoder.EncoderReleasePacket(&extra_info);
                    extra_info_sent.store(true, std::memory_order_relaxed);
                }
            }

            std::string packet_error;
            bool had_packets = false;
            if (!push_encoder_packets(&encoder, &publisher, &latest_pipeline_delay_ms,
                                    &had_packets, &packet_error)) {
                set_fatal_error(packet_error);
                break;
            }
            if (had_packets) {
                published_packets.fetch_add(1, std::memory_order_relaxed);
                ++published_frames_local;
                const auto now = std::chrono::steady_clock::now();
                const auto elapsed_ms = static_cast<std::uint64_t>(
                    std::chrono::duration_cast<std::chrono::milliseconds>(now - packet_started_at).count());
                if (elapsed_ms > 0) {
                    latest_publish_fps.store(
                        static_cast<std::uint32_t>((published_frames_local * 1000ULL) / elapsed_ms),
                        std::memory_order_relaxed);
                }
            }

            if (stop_requested.load() && encode_done.load()) {
                break;
            }

            if (had_packets) {
                continue;
            }
            if (options.packet_idle_ms > 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(options.packet_idle_ms));
            } else {
                std::this_thread::yield();
            }
        }
    });

    const auto started_at = std::chrono::steady_clock::now();
    while (*run_flag && !stop_requested.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));

        if (options.log_interval > 0) {
            const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - started_at).count();
            if (elapsed_ms > 0 &&
                (elapsed_ms / 1000) >= options.log_interval &&
                ((elapsed_ms - 50) / 1000) < options.log_interval) {
                std::cout << "[rtsp] frames captured=" << captured_frames.load()
                          << " encoded=" << encoded_frames.load()
                          << " dropped_camera=" << dropped_camera_frames.load()
                          << " dropped_encode=" << dropped_encode_frames.load()
                          << " publish_fps=" << latest_publish_fps.load(std::memory_order_relaxed)
                          << " pipeline_delay_ms=" << latest_pipeline_delay_ms.load(std::memory_order_relaxed)
                          << std::endl;
            }
        }
    }
    request_stop();

    if (capture_thread.joinable()) {
        capture_thread.join();
    }
    if (rga_thread.joinable()) {
        rga_thread.join();
    }
    if (inference_thread.joinable()) {
        inference_thread.join();
    }
    if (encode_thread.joinable()) {
        encode_thread.join();
    }
    if (packet_thread.joinable()) {
        packet_thread.join();
    }

    {
        std::lock_guard<std::mutex> lock(camera_queue_mutex);
        while (!camera_queue.empty()) {
            const CameraTicket ticket = camera_queue.front();
            camera_queue.pop_front();
            if (ticket.frame_index >= 0) {
                (void)camera.back_frame(ticket.frame_index);
            }
        }
    }
    {
        std::lock_guard<std::mutex> lock(encode_queue_mutex);
        while (!encode_queue.empty()) {
            recycle_encode_task(encode_queue.front());
            encode_queue.pop_front();
        }
    }

    for (InferenceBufferSlot& slot : inference_buffer_pool) {
        release_debug_dmaheap_buffer(slot.buffer);
    }

    std::cout << "[rtsp] preview stopped" << std::endl;
    if (!fatal_error.empty()) {
        std::cerr << "[rtsp] " << fatal_error << std::endl;
        return 1;
    }
    return 0;
}
#endif

}  // namespace

RtspPreviewRunResult try_run_rtsp_preview_mode(int argc,
                                               char** argv,
                                               volatile sig_atomic_t* run_flag) {
    RtspPreviewOptions options;
    const VideoDetectionConfig video_config = parse_video_detection_config(argc, argv);
    std::string error;
    if (!parse_rtsp_preview_options(argc, argv, &options, &error)) {
        std::cerr << "[rtsp] " << error << std::endl;
        return {true, 1};
    }
    if (!options.enabled) {
        return {false, 0};
    }

#if !defined(RK3588_HAVE_RTSP_PREVIEW)
    (void)run_flag;
    std::cerr << "[rtsp] RTSP preview support is not compiled in; "
                 "missing rockchip_mpp or ZLMediaKit dependencies" << std::endl;
    return {true, 1};
#else
    return {true, run_rtsp_preview(options, video_config, run_flag)};
#endif
}
