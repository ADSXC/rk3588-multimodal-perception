#ifndef VIDEO_EXCAVATOR_INFERENCER_H
#define VIDEO_EXCAVATOR_INFERENCER_H

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

// 视频挖机检测运行参数。
struct VideoDetectionConfig {
    bool enabled = false;
    std::string model_path;
    int input_size = 640;
    float conf_threshold = 0.2f;
    float iou_threshold = 0.5f;
    int target_class = 0;
    int log_interval = 30;
    bool bgr_input = false;
};

// 单个检测框的统一表达。
struct VideoDetection {
    float x1 = 0.0f;
    float y1 = 0.0f;
    float x2 = 0.0f;
    float y2 = 0.0f;
    float score = 0.0f;
    int class_id = -1;
};

// 一帧视频的检测输出结果。
struct VideoEventResult {
    bool valid = false;
    bool has_excavator = false;
    std::uint64_t frame_number = 0;
    std::vector<VideoDetection> detections;
};

// RKNN 视频推理封装：加载 .rknn 模型并输出检测结果。
class VideoExcavatorInferencer {
public:
    VideoExcavatorInferencer();
    ~VideoExcavatorInferencer();

    VideoExcavatorInferencer(const VideoExcavatorInferencer&) = delete;
    VideoExcavatorInferencer& operator=(const VideoExcavatorInferencer&) = delete;

    // 初始化 RKNN 运行时和模型。
    [[nodiscard]] bool initialize(const VideoDetectionConfig& config);
    // 查询推理器是否可用。
    [[nodiscard]] bool is_ready() const;
    // 返回最近一次初始化/推理错误。
    [[nodiscard]] const char* last_error() const;

    // 直接从显示用 BGRX 缓冲区推理。
    [[nodiscard]] VideoEventResult infer_from_bgrx_fd(int fd, std::size_t size_bytes,
                                                      int width, int height,
                                                      int stride_bytes,
                                                      std::uint64_t frame_number);
    // 从已经完成预处理的 RGB/BGR 输入缓冲区推理。
    [[nodiscard]] VideoEventResult infer_from_preprocessed_fd(int fd, std::size_t size_bytes,
                                                              int width, int height,
                                                              int stride_bytes,
                                                              int original_width,
                                                              int original_height,
                                                              std::uint64_t frame_number);

private:
    // 隐藏 RKNN 相关内部状态。
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

#endif
