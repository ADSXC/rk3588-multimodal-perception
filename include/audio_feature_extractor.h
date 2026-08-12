#pragma once

#include <string>
#include <vector>

#include "audio_pipeline_types.h"

// 与 ONNX 音频模型输入布局一致的四维特征张量。
struct AudioFeatureTensor {
    std::vector<float> data;
    int batch = 1;
    int channels = 1;
    int mel_bins = 0;
    int frames = 0;
};

// 负责把固定窗口 PCM 波形转换成 log-Mel 特征。
class AudioFeatureExtractor {
public:
    // 使用给定前端配置初始化滤波器组等常量。
    explicit AudioFeatureExtractor(const AudioFrontendConfig& config = AudioFrontendConfig());

    const AudioFrontendConfig& config() const { return config_; }

    // 提取单个 1 秒窗口的模型输入特征。
    bool extract_window(const std::vector<float>& waveform,
                        AudioFeatureTensor* feature,
                        std::string* error) const;

private:
    AudioFrontendConfig config_;
    std::vector<float> mel_filterbank_;

    // 预先构建 Mel 滤波器组，避免每个窗口重复计算。
    void build_mel_filterbank();
};
