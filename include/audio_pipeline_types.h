#pragma once

#include <array>
#include <cstdint>
#include <string>

// 音频模型三分类标签，顺序需与训练输出保持一致。
enum class AudioLabelKind {
    kBackground = 0,
    kExcavatorRunning = 1,
    kBreakingDamage = 2,
    kUnknown = -1,
};

// 将音频标签转换为稳定的日志/CSV 字符串。
inline const char* audio_label_to_string(AudioLabelKind label) {
    switch (label) {
        case AudioLabelKind::kBackground:
            return "background";
        case AudioLabelKind::kExcavatorRunning:
            return "excavator_running";
        case AudioLabelKind::kBreakingDamage:
            return "breaking_damage";
        default:
            return "unknown";
    }
}

// 音频前处理公共配置，离线验证和实时链共用这一套约定。
struct AudioFrontendConfig {
    int sample_rate = 16000;
    int n_fft = 512;
    int win_length = 400;
    int hop_length = 160;
    int n_mels = 64;
    float f_min = 0.0f;
    float f_max = 8000.0f;
    float window_sec = 1.0f;
    float hop_sec = 0.5f;
};

// 单个音频窗口对应的统一事件结构。
struct AudioEvent {
    bool valid = false;
    std::uint64_t sequence_id = 0;
    double start_sec = 0.0;
    double end_sec = 0.0;
    AudioLabelKind label = AudioLabelKind::kUnknown;
    float score = 0.0f;
    std::array<float, 3> probabilities {{0.0f, 0.0f, 0.0f}};
};

// 单帧视频检测结果在融合层使用的最小事件结构。
struct VideoEvent {
    bool valid = false;
    std::uint64_t frame_number = 0;
    bool has_excavator = false;
    int detection_count = 0;
    float max_score = 0.0f;
};

// 风险融合后的统一业务输出。
struct RiskEvent {
    bool valid = false;
    std::uint64_t sequence_id = 0;
    int level = 0;
    std::string reason;
    AudioEvent audio_event;
    VideoEvent video_event;
};
