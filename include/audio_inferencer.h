#pragma once

#include <memory>
#include <string>

#include "audio_feature_extractor.h"
#include "audio_pipeline_types.h"

// 单个音频窗口的分类输出。
struct AudioClassificationResult {
    AudioLabelKind label = AudioLabelKind::kUnknown;
    float score = 0.0f;
    float probabilities[3] = {0.0f, 0.0f, 0.0f};
};

// ONNX Runtime 音频推理封装，负责加载模型和执行分类。
class AudioInferencer {
public:
    AudioInferencer();
    ~AudioInferencer();

    AudioInferencer(const AudioInferencer&) = delete;
    AudioInferencer& operator=(const AudioInferencer&) = delete;

    // 加载 ONNX 模型并创建会话。
    bool initialize(const std::string& model_path, std::string* error);
    // 查询推理器是否已经完成初始化。
    bool is_ready() const;
    // 对提取好的特征执行一次前向推理。
    bool classify(const AudioFeatureTensor& feature,
                  AudioClassificationResult* result,
                  std::string* error) const;

private:
    // 用 PImpl 隐藏 ORT 类型，减小头文件依赖。
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
