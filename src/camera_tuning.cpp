#include "camera_tuning.h"

// 相机调参与诊断实现文件：
// 负责 sensor control、自动增益、对比 dump 和源格式探测。

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <linux/ioctl.h>
#include <limits>
#include <sys/ioctl.h>
#include <unistd.h>

#include "app_config.h"

// 打开 sensor subdev 控制节点。
//
// 当前默认路径是 `/dev/v4l-subdev2`；如果外部传入了别的路径，就允许覆盖。
// 打开成功后，整个预览生命周期里都会复用这个 fd，避免频繁 open/close。
// 打开 sensor subdev 控制节点，整个预览生命周期内复用这一个 fd。
SensorController::SensorController(const char* path)
    : path_(path ? path : "/dev/v4l-subdev2") {
    fd_ = open(path_.c_str(), O_RDWR | O_CLOEXEC);
    if (fd_ < 0) {
        std::cerr << "[AUTO] open sensor control node failed: " << path_
                  << " error=" << strerror(errno) << std::endl;
    } else {
        std::cout << "[AUTO] sensor control node=" << path_ << std::endl;
    }
}

// 析构时只负责回收控制节点 fd。
// 析构时只负责回收控制节点 fd。
SensorController::~SensorController() {
    if (fd_ >= 0) {
        close(fd_);
    }
}

// 判断控制节点当前是否可用。
// 判断当前控制节点是否可用。
bool SensorController::is_valid() const {
    return fd_ >= 0;
}

// 读取一个标准 V4L2 控制项。
//
// 这里走 VIDIOC_G_CTRL，供自动增益读取 analogue_gain 等当前值。
// 读取一个标准 V4L2 控制项。
bool SensorController::get_ctrl(__u32 id, int& value) const {
    if (fd_ < 0) {
        return false;
    }
    struct v4l2_control ctrl;
    std::memset(&ctrl, 0, sizeof(ctrl));
    ctrl.id = id;
    if (ioctl(fd_, VIDIOC_G_CTRL, &ctrl) < 0) {
        return false;
    }
    value = ctrl.value;
    return true;
}

// 写入一个标准 V4L2 控制项。
//
// 这里走 VIDIOC_S_CTRL，供自动增益把新的 analogue_gain 写回 sensor。
// 写入一个标准 V4L2 控制项。
bool SensorController::set_ctrl(__u32 id, int value) const {
    if (fd_ < 0) {
        return false;
    }
    struct v4l2_control ctrl;
    std::memset(&ctrl, 0, sizeof(ctrl));
    ctrl.id = id;
    ctrl.value = value;
    return ioctl(fd_, VIDIOC_S_CTRL, &ctrl) == 0;
}

// 自动增益控制主逻辑。
//
// 这段代码追求的不是“最快追到目标亮度”，而是“尽量稳地接近目标亮度”。
// 所以整个过程不是看到亮就减、看到暗就加，而是多加了几层保护：
// 1. 先跳过启动初期的 warmup 帧；
// 2. 用指数平滑后的 filtered_y 代替单帧亮度；
// 3. 用 deadband / outer_deadband 建立“稳定区”和“必须脱锁区”；
// 4. 用 hits、interval、reverse_interval 限制调节频率；
// 5. 每次只做很小的步进，避免出现明显闪烁。
// 自动增益闭环：尽量平滑地把画面亮度拉向目标值，而不是激进抖动调节。
void maybe_auto_adjust_gain(SensorController& sensor, const Nv12Stats& stats, uint64_t frame_count,
                            AutoGainState& state) {
    if (!auto_gain_enabled() || !sensor.is_valid() || !stats.valid) {
        return;
    }

    const int warmup_frames = std::max(0, env_int("RK3588_AUTO_GAIN_WARMUP", 90));
    if (frame_count < static_cast<uint64_t>(warmup_frames)) {
        return;
    }

    const int target_y = std::max(8, env_int("RK3588_TARGET_Y", 72));
    const int deadband = std::max(2, env_int("RK3588_TARGET_Y_DEADBAND", 16));
    const int outer_deadband = std::max(deadband + 4, env_int("RK3588_TARGET_Y_OUTER_DEADBAND", 26));
    const int interval = std::max(1, env_int("RK3588_AUTO_GAIN_INTERVAL", 75));
    const int reverse_interval = std::max(interval, env_int("RK3588_AUTO_GAIN_REVERSE_INTERVAL", 180));
    const int step_up = std::max(1, env_int("RK3588_AUTO_GAIN_STEP_UP", 2));
    const int step_down = std::max(1, env_int("RK3588_AUTO_GAIN_STEP_DOWN", 1));
    const int required_hits = std::max(1, env_int("RK3588_AUTO_GAIN_CONFIRM", 4));
    const int settle_required_hits = std::max(1, env_int("RK3588_AUTO_GAIN_SETTLE_CONFIRM", 6));
    const int alpha_raw = env_int("RK3588_AUTO_GAIN_ALPHA", 20);
    const int alpha_percent = std::max(5, std::min(95, alpha_raw));
    const double alpha = static_cast<double>(alpha_percent) / 100.0;

    // 第一次用当前亮度初始化 filtered_y，后续再做指数平滑。
    if (!state.initialized) {
        state.filtered_y = stats.y_avg;
        state.initialized = true;
    } else {
        state.filtered_y = (state.filtered_y * (1.0 - alpha)) + (stats.y_avg * alpha);
    }

    const bool in_deadband = std::fabs(state.filtered_y - target_y) <= deadband;
    const bool outside_outer_band = std::fabs(state.filtered_y - target_y) > outer_deadband;

    // 进入目标亮度附近后，先累计 settle_hits。
    // 连续稳定够久再锁定，可以减少“刚进入目标区又马上再调”的抖动。
    if (in_deadband) {
        state.settle_hits += 1;
        state.under_target_hits = 0;
        state.over_target_hits = 0;
        if (state.settle_hits >= settle_required_hits) {
            state.locked = true;
        }
        return;
    }

    state.settle_hits = 0;
    if (state.locked && !outside_outer_band) {
        return;
    }
    if (state.locked && outside_outer_band) {
        state.locked = false;
    }

    int desired_direction = 0;
    if (state.filtered_y < (target_y - deadband)) {
        desired_direction = 1;
        state.under_target_hits += 1;
        state.over_target_hits = 0;
    } else if (state.filtered_y > (target_y + deadband)) {
        desired_direction = -1;
        state.over_target_hits += 1;
        state.under_target_hits = 0;
    } else {
        state.under_target_hits = 0;
        state.over_target_hits = 0;
        return;
    }

    // 调节方向反转时，额外延长等待时间，减少来回拉扯。
    const uint64_t since_last = (state.last_adjust_frame == 0)
        ? UINT64_MAX
        : (frame_count - state.last_adjust_frame);
    const int current_interval =
        (state.last_direction != 0 && desired_direction != state.last_direction)
            ? reverse_interval
            : interval;
    if (since_last < static_cast<uint64_t>(current_interval)) {
        return;
    }

    int gain = 0;
    if (!sensor.get_ctrl(V4L2_CID_ANALOGUE_GAIN, gain)) {
        return;
    }

    int new_gain = gain;
    if (desired_direction > 0 && state.under_target_hits >= required_hits && gain < 240) {
        new_gain = std::min(240, gain + step_up);
    } else if (desired_direction < 0 && state.over_target_hits >= required_hits && gain > 0) {
        new_gain = std::max(0, gain - step_down);
    }

    if (new_gain != gain && sensor.set_ctrl(V4L2_CID_ANALOGUE_GAIN, new_gain)) {
        state.last_adjust_frame = frame_count;
        state.last_direction = desired_direction;
        state.under_target_hits = 0;
        state.over_target_hits = 0;
        std::cout << "[AUTO] analogue_gain " << gain << " -> " << new_gain
                  << " because Y avg=" << stats.y_avg
                  << " filtered_y=" << state.filtered_y
                  << " target=" << target_y
                  << " hits=" << required_hits
                  << " locked=" << (state.locked ? 1 : 0)
                  << " dir=" << desired_direction << std::endl;
    }
}

// 对比 dump 逻辑。
//
// 它会把同一帧分别走“显示输出路径”和“辅助调试路径”，然后：
// 1. 两路各落盘一次；
// 2. 两路各输出一次 RGB 统计；
//
// 这样可以验证显示路径和辅助路径是否一致，便于排查 RGA/显示端差异。
// 对比 dump：让显示路径和调试路径各导出一次，便于离线比较。
void maybe_dump_compare_frame(RgaFilter& filter, V4L2Capture& camera, int cam_index,
                              DrmDisplay& display, int out_index, const DebugBuffer& debug_buffer) {
    if (debug_buffer.fd < 0 || debug_buffer.size == 0 || debug_buffer.stride == 0) {
        return;
    }

    static bool compare_dumped = false;
    if (compare_dumped) {
        return;
    }

    const int debug_dst_stride_pixels = static_cast<int>(debug_buffer.stride / 4);
    const int debug_ret = filter.prepare_for_display(
        camera.buffers[cam_index].dbuf_fd, camera.buffers[cam_index].length,
        camera.get_width(), camera.get_height(), static_cast<int>(camera.get_stride()),
        debug_buffer.fd, debug_buffer.size,
        display.get_width(), display.get_height(), debug_dst_stride_pixels);
    if (debug_ret < 0) {
        std::cerr << "[DEBUG] compare path RGA failed" << std::endl;
        return;
    }

    const bool ok_display = dump_rgb_frame_once("/mnt/nfs_test/test_camera/frame_rgb_1280x720_xrgb.bin",
                                                display.get_buffer_fd(out_index),
                                                display.get_buffer_size_bytes(out_index));
    const bool ok_debug = dump_rgb_frame_once("/mnt/nfs_test/test_camera/frame_rgb_1280x720_dmaheap.bin",
                                              debug_buffer.fd, debug_buffer.size);
    analyze_rgb_fd_once("display", display.get_buffer_fd(out_index),
                        display.get_buffer_size_bytes(out_index),
                        display.get_width(), display.get_height(),
                        display.get_buffer_stride_bytes(out_index));
    analyze_rgb_fd_once("debug", debug_buffer.fd, debug_buffer.size,
                        display.get_width(), display.get_height(), debug_buffer.stride);
    compare_dumped = ok_display && ok_debug;
}

// NV12/NV21 源格式探测逻辑。
//
// 只有显式开启 AUTO_SRC_FMT 时才运行，避免正常路径受首帧不稳定影响。
// 实现方式是：
// 1. 用同一帧分别按 NV12 和 NV21 解释；
// 2. 对两次 RGB 结果分别打分；
// 3. 选择得分更低的那个作为最终源格式。
// 自动探测当前源格式更像 NV12 还是 NV21。
void maybe_probe_source_format(RgaFilter& filter, V4L2Capture& camera, int cam_index,
                               DrmDisplay& display, const DebugBuffer& probe_buffer) {
    static bool probed = false;
    if (probed || !auto_source_format_enabled() || probe_buffer.fd < 0) {
        return;
    }

    const int probe_formats[] = {RK_FORMAT_YCbCr_420_SP, RK_FORMAT_YCrCb_420_SP};
    double best_score = std::numeric_limits<double>::max();
    int best_format = filter.source_format();

    for (int format : probe_formats) {
        filter.set_source_format(format);
        const int ret = filter.prepare_for_display(
            camera.buffers[cam_index].dbuf_fd, camera.buffers[cam_index].length,
            camera.get_width(), camera.get_height(), static_cast<int>(camera.get_stride()),
            probe_buffer.fd, probe_buffer.size,
            display.get_width(), display.get_height(), static_cast<int>(probe_buffer.stride / 4));
        if (ret < 0) {
            continue;
        }

        const RgbStats stats = collect_rgb_stats_from_fd(probe_buffer.fd, probe_buffer.size,
                                                         display.get_width(), display.get_height(),
                                                         probe_buffer.stride);
        if (!stats.valid) {
            continue;
        }

        const double score = auto_format_score(stats);
        std::cout << "[AUTO] probe src_fmt=" << format_name(format)
                  << " score=" << score
                  << " avg_rgb=" << stats.r_avg << ',' << stats.g_avg << ',' << stats.b_avg
                  << " center_bgrx=" << static_cast<int>(stats.center_b) << ','
                  << static_cast<int>(stats.center_g) << ','
                  << static_cast<int>(stats.center_r) << ','
                  << static_cast<int>(stats.center_x) << std::endl;
        if (score < best_score) {
            best_score = score;
            best_format = format;
        }
    }

    filter.set_source_format(best_format);
    std::cout << "[AUTO] selected source format=" << filter.source_format_name() << std::endl;
    probed = true;
}
