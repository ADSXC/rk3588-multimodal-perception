#ifndef CAMERA_TUNING_H
#define CAMERA_TUNING_H

#include <cstdint>
#include <string>

#include <linux/videodev2.h>

#include "drm_display.h"
#include "frame_analyzer.h"
#include "rga_filter.h"
#include "v4l2_capture.h"

// 自动增益闭环在跨帧运行时需要保留的历史状态。
struct AutoGainState {
    bool initialized = false;
    double filtered_y = 0.0;
    uint64_t last_adjust_frame = 0;
    int under_target_hits = 0;
    int over_target_hits = 0;
    int settle_hits = 0;
    int last_direction = 0;
    bool locked = false;
};

// 轻量 sensor subdev 控制封装：
// 当前主要用于读写 analogue_gain 等 V4L2 control。
class SensorController {
public:
    explicit SensorController(const char* path);
    ~SensorController();

    // 判断控制节点当前是否可用。
    bool is_valid() const;

    // 读取一个标准 V4L2 控制项。
    bool get_ctrl(__u32 id, int& value) const;

    // 写入一个标准 V4L2 控制项。
    bool set_ctrl(__u32 id, int value) const;

private:
    std::string path_;
    int fd_ = -1;
};

// 根据当前 NV12 统计结果尝试做一次自动增益调节。
void maybe_auto_adjust_gain(SensorController& sensor, const Nv12Stats& stats,
                            uint64_t frame_count, AutoGainState& state);

// 把显示路径和调试路径都各自 dump/统计一次，便于比较两路 RGB 是否一致。
void maybe_dump_compare_frame(RgaFilter& filter, V4L2Capture& camera, int cam_index,
                              DrmDisplay& display, int out_index,
                              const DebugBuffer& debug_buffer);

// 仅在显式开启诊断时，探测当前源格式更像 NV12 还是 NV21。
void maybe_probe_source_format(RgaFilter& filter, V4L2Capture& camera, int cam_index,
                               DrmDisplay& display, const DebugBuffer& probe_buffer);

#endif
