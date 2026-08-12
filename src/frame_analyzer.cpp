#include "frame_analyzer.h"

// 图像统计与调试实现文件：
// 负责 NV12/RGB 统计、一次性 dump，以及自动格式探测打分。

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <limits>
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <unistd.h>

namespace {

// 底层的一次性二进制写盘工具。
//
// 它接收调用方传入的 dumped_flag，只有第一次会真正落盘，后续同一路径直接返回。
// 用来避免调试模式下每一帧都覆盖同一个 dump 文件。
// 只在第一次调用时落盘，避免调试模式持续刷盘。
bool dump_binary_once(const char* path, const void* data, size_t size, bool& dumped_flag,
                      const char* label) {
    if (dumped_flag) {
        return true;
    }

    int out = open(path, O_CREAT | O_TRUNC | O_WRONLY, 0644);
    if (out < 0) {
        perror("open binary dump");
        return false;
    }

    const ssize_t written = write(out, data, size);
    close(out);
    if (written < 0 || static_cast<size_t>(written) != size) {
        perror("write binary dump");
        return false;
    }

    std::cout << "[DUMP] wrote " << label << " to " << path << std::endl;
    dumped_flag = true;
    return true;
}

// 调试缓冲区底层分配函数，供不同类型的 RGB 缓冲区复用。
bool alloc_dmaheap_buffer_internal(size_t size, DebugBuffer& buffer, uint32_t stride_bytes,
                                   const char* label) {
    int heap_fd = open("/dev/dma_heap/cma", O_RDWR | O_CLOEXEC);
    if (heap_fd < 0) {
        std::perror(label);
        return false;
    }

    dma_heap_allocation_data data{};
    data.len = size;
    data.fd_flags = O_RDWR | O_CLOEXEC;
    if (ioctl(heap_fd, DMA_HEAP_IOCTL_ALLOC, &data) < 0) {
        std::perror(label);
        close(heap_fd);
        return false;
    }
    close(heap_fd);

    buffer.fd = data.fd;
    buffer.size = size;
    buffer.stride = stride_bytes;
    return true;
}

}  // namespace

// 把一块 RGB 缓冲区通过 fd 映射到用户态并写盘。
//
// 这里之所以单独保留 display/debug 两个静态标记，是因为显示输出和调试输出
// 各自都只需要保留一份样本，避免正常运行时反复刷盘。
// 把 RGB fd 映射到用户态并落盘一次。
bool dump_rgb_frame_once(const char* path, int fd, size_t size) {
    static bool dumped_display = false;
    static bool dumped_debug = false;
    bool* dumped = nullptr;
    if (std::strcmp(path, "/mnt/nfs_test/test_camera/frame_rgb_1280x720_xrgb.bin") == 0) {
        dumped = &dumped_display;
    } else if (std::strcmp(path, "/mnt/nfs_test/test_camera/frame_rgb_1280x720_dmaheap.bin") == 0) {
        dumped = &dumped_debug;
    }

    if (dumped && *dumped) {
        return true;
    }

    void* addr = mmap(nullptr, size, PROT_READ, MAP_SHARED, fd, 0);
    if (addr == MAP_FAILED) {
        perror("mmap rgb dump");
        return false;
    }

    int out = open(path, O_CREAT | O_TRUNC | O_WRONLY, 0644);
    if (out < 0) {
        perror("open rgb dump");
        munmap(addr, size);
        return false;
    }

    const ssize_t written = write(out, addr, size);
    if (written < 0 || static_cast<size_t>(written) != size) {
        perror("write rgb dump");
        close(out);
        munmap(addr, size);
        return false;
    }

    std::cout << "[DUMP] wrote RGB frame to " << path << std::endl;
    close(out);
    munmap(addr, size);
    if (dumped) {
        *dumped = true;
    }
    return true;
}

// 统计当前相机缓冲区中的 NV12 数据分布。
//
// 实现大致分三步：
// 1. 校验 cam_index 和缓冲区长度是否合法；
// 2. 遍历 Y 平面，统计亮度 min/max/avg；
// 3. 遍历 UV 平面，统计色度 min/max/avg，并额外抓取中心区域一段 Y 样本。
// 统计一帧 NV12 的亮度/色度范围和平均值。
Nv12Stats collect_nv12_stats(const V4L2Capture& camera, int cam_index) {
    Nv12Stats stats;
    if (cam_index < 0 || static_cast<size_t>(cam_index) >= camera.buffers.size()) {
        return stats;
    }

    const auto& buf = camera.buffers[cam_index];
    if (!buf.start || buf.start == MAP_FAILED) {
        return stats;
    }

    const auto* base = static_cast<const uint8_t*>(buf.start);
    const int width = camera.get_width();
    const int height = camera.get_height();
    const int y_stride = static_cast<int>(camera.get_stride());
    const size_t y_plane_size = static_cast<size_t>(y_stride) * height;
    const size_t uv_plane_size = y_plane_size / 2;
    if (buf.length < y_plane_size + uv_plane_size) {
        std::cerr << "[ANALYZE][NV12] buffer too small: " << buf.length << std::endl;
        return stats;
    }

    stats.valid = true;
    stats.y_min = std::numeric_limits<uint8_t>::max();
    stats.u_min = std::numeric_limits<uint8_t>::max();
    stats.v_min = std::numeric_limits<uint8_t>::max();

    uint64_t y_sum = 0;
    for (int y = 0; y < height; ++y) {
        const auto* row = base + static_cast<size_t>(y) * y_stride;
        for (int x = 0; x < width; ++x) {
            const uint8_t value = row[x];
            stats.y_min = std::min(stats.y_min, value);
            stats.y_max = std::max(stats.y_max, value);
            y_sum += value;
        }
    }
    stats.y_avg = static_cast<double>(y_sum) / static_cast<double>(width * height);

    const auto* uv = base + y_plane_size;
    uint64_t u_sum = 0;
    uint64_t v_sum = 0;
    size_t uv_samples = 0;
    for (int y = 0; y < height / 2; ++y) {
        const auto* row = uv + static_cast<size_t>(y) * y_stride;
        for (int x = 0; x + 1 < width; x += 2) {
            const uint8_t u = row[x];
            const uint8_t v = row[x + 1];
            stats.u_min = std::min(stats.u_min, u);
            stats.u_max = std::max(stats.u_max, u);
            stats.v_min = std::min(stats.v_min, v);
            stats.v_max = std::max(stats.v_max, v);
            u_sum += u;
            v_sum += v;
            ++uv_samples;
        }
    }

    if (uv_samples > 0) {
        stats.u_avg = static_cast<double>(u_sum) / uv_samples;
        stats.v_avg = static_cast<double>(v_sum) / uv_samples;
    }

    const int center_y = height / 2;
    const int center_x = width / 2;
    const auto* center_row = base + static_cast<size_t>(center_y) * y_stride;
    for (int i = 0; i < 16 && center_x + i < width; ++i) {
        stats.center_values[i] = center_row[center_x + i];
        ++stats.center_count;
    }

    return stats;
}

// 把当前 NV12 帧的统计结果打印出来，并把原始 NV12 数据写盘一次。
//
// 这个函数只在第一次分析时真正输出，目的是保留一份稳定样本用于离线排查。
// 打印一次 NV12 统计日志，并导出原始帧样本。
void analyze_nv12_once(const V4L2Capture& camera, int cam_index, const Nv12Stats& stats) {
    static bool analyzed = false;
    static bool dumped = false;
    if (analyzed || !stats.valid || cam_index < 0 ||
        static_cast<size_t>(cam_index) >= camera.buffers.size()) {
        return;
    }

    const auto& buf = camera.buffers[cam_index];
    const auto* base = static_cast<const uint8_t*>(buf.start);
    const int y_stride = static_cast<int>(camera.get_stride());
    const size_t y_plane_size = static_cast<size_t>(y_stride) * camera.get_height();
    const size_t uv_plane_size = y_plane_size / 2;

    std::cout << "[ANALYZE][NV12] Y min=" << static_cast<int>(stats.y_min)
              << " max=" << static_cast<int>(stats.y_max)
              << " avg=" << stats.y_avg
              << " U min=" << static_cast<int>(stats.u_min)
              << " max=" << static_cast<int>(stats.u_max)
              << " avg=" << stats.u_avg
              << " V min=" << static_cast<int>(stats.v_min)
              << " max=" << static_cast<int>(stats.v_max)
              << " avg=" << stats.v_avg << std::endl;

    std::cout << "[ANALYZE][NV12] center Y 16 bytes:";
    for (int i = 0; i < stats.center_count; ++i) {
        std::cout << ' ' << stats.center_values[i];
    }
    std::cout << std::endl;

    dump_binary_once("/mnt/nfs_test/test_camera/frame_nv12_current_1280x720.bin",
                     base, y_plane_size + uv_plane_size, dumped, "NV12 frame");
    analyzed = true;
}

// 从一个 RGB fd 中读取像素数据，统计三通道分布。
//
// 这里默认按 BGRX8888 的内存布局解析，因为显示链最终落地的就是这个格式。
// 统计一帧 BGRX/RGBX 缓冲区的三通道分布。
RgbStats collect_rgb_stats_from_fd(int fd, size_t size, int width, int height, uint32_t stride) {
    RgbStats stats;
    void* addr = mmap(nullptr, size, PROT_READ, MAP_SHARED, fd, 0);
    if (addr == MAP_FAILED) {
        perror("mmap rgb analyze");
        return stats;
    }

    const auto* base = static_cast<const uint8_t*>(addr);
    stats.valid = true;
    stats.b_min = std::numeric_limits<uint8_t>::max();
    stats.g_min = std::numeric_limits<uint8_t>::max();
    stats.r_min = std::numeric_limits<uint8_t>::max();

    uint64_t b_sum = 0;
    uint64_t g_sum = 0;
    uint64_t r_sum = 0;

    for (int y = 0; y < height; ++y) {
        const auto* row = base + static_cast<size_t>(y) * stride;
        for (int x = 0; x < width; ++x) {
            const auto* px = row + static_cast<size_t>(x) * 4;
            const uint8_t b = px[0];
            const uint8_t g = px[1];
            const uint8_t r = px[2];
            stats.b_min = std::min(stats.b_min, b);
            stats.b_max = std::max(stats.b_max, b);
            stats.g_min = std::min(stats.g_min, g);
            stats.g_max = std::max(stats.g_max, g);
            stats.r_min = std::min(stats.r_min, r);
            stats.r_max = std::max(stats.r_max, r);
            b_sum += b;
            g_sum += g;
            r_sum += r;
        }
    }

    const double pixels = static_cast<double>(width) * height;
    stats.b_avg = b_sum / pixels;
    stats.g_avg = g_sum / pixels;
    stats.r_avg = r_sum / pixels;

    const int center_y = height / 2;
    const int center_x = width / 2;
    const auto* center_px = base + static_cast<size_t>(center_y) * stride +
                            static_cast<size_t>(center_x) * 4;
    stats.center_b = center_px[0];
    stats.center_g = center_px[1];
    stats.center_r = center_px[2];
    stats.center_x = center_px[3];

    munmap(addr, size);
    return stats;
}

// 针对显示路径或调试路径输出一次 RGB 统计日志。
//
// 调用前不需要自己做去重；函数内部会按 tag 只打印一次。
// 按标签输出一次 RGB 诊断日志，避免重复刷屏。
void analyze_rgb_fd_once(const char* tag, int fd, size_t size, int width, int height,
                         uint32_t stride) {
    static bool analyzed_display = false;
    static bool analyzed_debug = false;
    bool* analyzed = nullptr;
    if (std::strcmp(tag, "display") == 0) {
        analyzed = &analyzed_display;
    } else if (std::strcmp(tag, "debug") == 0) {
        analyzed = &analyzed_debug;
    }
    if (analyzed && *analyzed) {
        return;
    }

    const RgbStats stats = collect_rgb_stats_from_fd(fd, size, width, height, stride);
    if (!stats.valid) {
        return;
    }

    std::cout << "[ANALYZE][RGB][" << tag << "] "
              << "R min=" << static_cast<int>(stats.r_min)
              << " max=" << static_cast<int>(stats.r_max)
              << " avg=" << stats.r_avg
              << " G min=" << static_cast<int>(stats.g_min)
              << " max=" << static_cast<int>(stats.g_max)
              << " avg=" << stats.g_avg
              << " B min=" << static_cast<int>(stats.b_min)
              << " max=" << static_cast<int>(stats.b_max)
              << " avg=" << stats.b_avg << std::endl;

    std::cout << "[ANALYZE][RGB][" << tag << "] center BGRX="
              << static_cast<int>(stats.center_b) << ','
              << static_cast<int>(stats.center_g) << ','
              << static_cast<int>(stats.center_r) << ','
              << static_cast<int>(stats.center_x) << std::endl;

    if (analyzed) {
        *analyzed = true;
    }
}

// 为调试路径申请一块独立的 CMA 缓冲区。
//
// 这块缓冲区主要服务于两类场景：
// 1. compare dump：把显示路径和辅助路径都 dump 出来做比较；
// 2. source probe：同一帧分别按 NV12/NV21 解释后再做评分。
// 申请 compare dump / probe 使用的调试缓冲区。
bool alloc_debug_dmaheap_buffer(int width, int height, DebugBuffer& buffer) {
    const uint32_t stride = static_cast<uint32_t>((width * 4 + 63) & ~63);
    const size_t size = static_cast<size_t>(stride) * height;
    if (!alloc_dmaheap_buffer_internal(size, buffer, stride,
                                       "DMA_HEAP_IOCTL_ALLOC for debug buffer")) {
        return false;
    }
    std::cout << "[DEBUG] allocated dma_heap compare buffer fd=" << buffer.fd
              << " stride=" << buffer.stride << " size=" << buffer.size << std::endl;
    return true;
}

// 申请 RGB888 缓冲区，主要供视频推理链预处理输出使用。
bool alloc_rgb888_dmaheap_buffer(int width, int height, DebugBuffer& buffer) {
    const uint32_t stride = static_cast<uint32_t>(width * 3);
    const size_t size = static_cast<size_t>(stride) * static_cast<size_t>(height);
    if (!alloc_dmaheap_buffer_internal(size, buffer, stride,
                                       "DMA_HEAP_IOCTL_ALLOC for rgb888 buffer")) {
        return false;
    }
    std::cout << "[DEBUG] allocated dma_heap rgb888 buffer fd=" << buffer.fd
              << " stride=" << buffer.stride << " size=" << buffer.size << std::endl;
    return true;
}

// 释放调试缓冲区，并把状态清零，防止重复 close 或误用旧句柄。
// 释放调试缓冲区并清空其状态。
void release_debug_dmaheap_buffer(DebugBuffer& buffer) {
    if (buffer.fd >= 0) {
        close(buffer.fd);
        buffer.fd = -1;
    }
    buffer.size = 0;
    buffer.stride = 0;
}

// 为一次 RGB 解释结果打分，用于 NV12/NV21 自动探测。
//
// 评分思路不是追求“绝对正确颜色”，而是优先排除明显偏色：
// - 三通道越失衡，分数越高；
// - 绿色或蓝色明显偏置时，额外加罚分；
// - 整体太暗的图像不稳定，因此给亮度一个轻微负项，鼓励更可信的结果。
// 根据 RGB 分布为一次 NV12/NV21 解释结果打分，分数越低越可信。
double auto_format_score(const RgbStats& stats) {
    const double imbalance = std::fabs(stats.r_avg - stats.g_avg) +
                             std::fabs(stats.g_avg - stats.b_avg) +
                             std::fabs(stats.b_avg - stats.r_avg);
    const double green_bias = std::max(0.0, stats.g_avg - ((stats.r_avg + stats.b_avg) * 0.5));
    const double blue_bias = std::max(0.0, stats.b_avg - ((stats.r_avg + stats.g_avg) * 0.5));
    const double brightness = (stats.r_avg + stats.g_avg + stats.b_avg) / 3.0;
    return imbalance + (green_bias * 0.35) + (blue_bias * 0.35) - (brightness * 0.05);
}
