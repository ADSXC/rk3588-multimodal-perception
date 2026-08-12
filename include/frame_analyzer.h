#ifndef FRAME_ANALYZER_H
#define FRAME_ANALYZER_H

#include <cstddef>
#include <cstdint>

#include "v4l2_capture.h"

// 单帧 NV12 图像的亮度/色度统计信息。
struct Nv12Stats {
    bool valid = false;
    uint8_t y_min = 0;
    uint8_t y_max = 0;
    uint8_t u_min = 0;
    uint8_t u_max = 0;
    uint8_t v_min = 0;
    uint8_t v_max = 0;
    double y_avg = 0.0;
    double u_avg = 0.0;
    double v_avg = 0.0;
    int center_values[16] = {0};
    int center_count = 0;
};

// 单帧 RGB 图像三通道的统计信息。
struct RgbStats {
    bool valid = false;
    uint8_t b_min = 0;
    uint8_t b_max = 0;
    uint8_t g_min = 0;
    uint8_t g_max = 0;
    uint8_t r_min = 0;
    uint8_t r_max = 0;
    double b_avg = 0.0;
    double g_avg = 0.0;
    double r_avg = 0.0;
    uint8_t center_b = 0;
    uint8_t center_g = 0;
    uint8_t center_r = 0;
    uint8_t center_x = 0;
};

// 调试辅助用的 RGB 缓冲区描述。
struct DebugBuffer {
    int fd = -1;
    size_t size = 0;
    uint32_t stride = 0;
};

// 把一帧 RGB 数据只落盘一次，避免持续覆盖同一路径。
bool dump_rgb_frame_once(const char* path, int fd, size_t size);

// 统计当前相机缓冲区中的 NV12 亮度/色度分布。
Nv12Stats collect_nv12_stats(const V4L2Capture& camera, int cam_index);

// 输出一次 NV12 诊断日志，并把当前原始帧落盘一次。
void analyze_nv12_once(const V4L2Capture& camera, int cam_index, const Nv12Stats& stats);

// 从 RGB fd 读取像素数据，并统计三通道分布。
RgbStats collect_rgb_stats_from_fd(int fd, size_t size, int width, int height, uint32_t stride);

// 输出一次 RGB 诊断日志，用于显示链或调试链排查。
void analyze_rgb_fd_once(const char* tag, int fd, size_t size, int width, int height,
                         uint32_t stride);

// 申请一块用于 compare dump / source probe 的 CMA RGB 缓冲区。
bool alloc_debug_dmaheap_buffer(int width, int height, DebugBuffer& buffer);

// 申请一块 RGB888 缓冲区，主要供视频推理链预处理输出使用。
bool alloc_rgb888_dmaheap_buffer(int width, int height, DebugBuffer& buffer);

// 释放调试缓冲区。
void release_debug_dmaheap_buffer(DebugBuffer& buffer);

// 为一次 RGB 解释结果打分，分数越低越可能是正确的 NV12/NV21 解释。
double auto_format_score(const RgbStats& stats);

#endif
