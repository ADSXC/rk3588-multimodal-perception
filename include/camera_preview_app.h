#ifndef CAMERA_PREVIEW_APP_H
#define CAMERA_PREVIEW_APP_H

#include <atomic>
#include <cstddef>
#include <csignal>
#include <cstdint>
#include <mutex>
#include <thread>
#include <vector>

#include "audio_live_runner.h"
#include "audio_pipeline_types.h"
#include "camera_tuning.h"
#include "drm_display.h"
#include "frame_analyzer.h"
#include "rga_filter.h"
#include "risk_fusion.h"
#include "v4l2_capture.h"
#include "video_excavator_inferencer.h"

// 统一主程序总控：
// 1. 拉起视频采集、显示、推理线程；
// 2. 挂接音频常驻线程；
// 3. 汇总最新音视频结果并生成 RiskEvent。
class CameraPreviewApp {
public:
    // 线程之间只传递“哪一个相机缓冲区可用”这类轻量票据，
    // 不直接搬运整帧图像数据。
    struct FrameTicket {
        int camera_index = -1;
        std::uint64_t frame_number = 0;
    };

    // run_flag 由 main 持有，当前类只读它来判断是否需要退出。
    explicit CameraPreviewApp(volatile sig_atomic_t* run_flag,
                              const VideoDetectionConfig& video_config = VideoDetectionConfig(),
                              const AudioRuntimeConfig& audio_config = AudioRuntimeConfig());
    ~CameraPreviewApp();

    CameraPreviewApp(const CameraPreviewApp&) = delete;
    CameraPreviewApp& operator=(const CameraPreviewApp&) = delete;

    // 运行完整的统一主程序。
    [[nodiscard]] int run();

private:
    // 初始化视频采集链：格式协商、缓冲区申请、DMABUF 绑定、stream on。
    [[nodiscard]] bool initialize_camera();

    // 初始化 Weston/Wayland 显示链。
    [[nodiscard]] bool initialize_display();

    // 根据环境变量或默认策略选择 RGA 输入格式。
    void configure_source_format();

    // 仅在调试模式下申请辅助缓冲区。
    void initialize_debug_buffer();

    // 为视频 NPU 推理申请固定数量的预处理输出槽位。
    [[nodiscard]] bool initialize_inference_buffer_pool();
    void release_inference_buffer_pool();

    // 视频三线程主循环。
    void capture_loop();
    void render_loop();
    void inference_loop();

    // 处理单帧：统计、RGA、显示、推理分发都在这里串起来。
    [[nodiscard]] bool process_one_frame(const FrameTicket& ticket);

    // 推理槽位状态机：空闲、待推理、推理中。
    enum class InferenceSlotState {
        Free,
        Ready,
        Processing,
    };

    // 单个推理槽位既保存缓冲区资源，也保存与该帧相关的元数据。
    struct InferenceBufferSlot {
        DebugBuffer buffer;
        InferenceSlotState state = InferenceSlotState::Free;
        std::uint64_t last_frame_number = 0;
        int original_width = 0;
        int original_height = 0;
    };

    // 申请、回收、标记推理槽位。
    [[nodiscard]] int acquire_inference_buffer_slot(std::uint64_t frame_number);
    void release_inference_buffer_slot(std::size_t slot_index, std::uint64_t frame_number);
    void mark_inference_buffer_slot_ready(std::size_t slot_index,
                                          int original_width,
                                          int original_height,
                                          std::uint64_t frame_number);

    // 读取最近一次视频检测结果和风险结果。
    [[nodiscard]] VideoEventResult latest_detection_result() const;
    [[nodiscard]] RiskEvent latest_risk_event() const;

    // 用最新的视频检测结果和音频事件更新风险事件。
    void update_latest_risk_event(const VideoEventResult& video_result);

    // 发出全局停机请求，并唤醒所有等待中的线程。
    void request_stop();

    volatile sig_atomic_t* run_flag_;
    std::atomic<bool> stop_requested_{false};

    // 长生命周期资源：相机、显示、RGA、推理器、音频线程都由总控统一管理。
    V4L2Capture camera_;
    DrmDisplay display_;
    RgaFilter filter_;
    SensorController sensor_;
    AutoGainState gain_state_;
    DebugBuffer debug_buffer_;
    std::vector<InferenceBufferSlot> inference_buffer_pool_;
    std::size_t inference_buffer_cursor_ = 0;
    VideoDetectionConfig video_config_;
    AudioRuntimeConfig audio_config_;
    VideoExcavatorInferencer video_inferencer_;
    bool video_inferencer_ready_ = false;
    AudioLiveRunner audio_live_runner_;

    // 给日志、自动增益和风控输出提供统一的帧号基准。
    std::uint64_t frame_count_ = 0;

    // 当前线程模型：
    // - capture_thread_ 负责取帧；
    // - render_thread_ 负责显示链；
    // - inference_thread_ 负责视频推理链。
    std::thread capture_thread_;
    std::thread render_thread_;
    std::thread inference_thread_;
    mutable std::mutex inference_pool_mutex_;
    mutable std::mutex latest_detection_mutex_;
    mutable std::mutex latest_risk_mutex_;
    VideoEventResult latest_detection_result_;
    RiskEvent latest_risk_event_;
    std::uint64_t last_logged_risk_sequence_ = 0;
};

#endif
