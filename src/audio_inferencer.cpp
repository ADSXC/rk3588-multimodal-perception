#include "audio_inferencer.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <vector>

#if defined(RK3588_HAVE_ONNXRUNTIME)
#include <onnxruntime_cxx_api.h>
#endif

struct AudioInferencer::Impl {
    bool ready = false;
    std::string model_path;
#if defined(RK3588_HAVE_ONNXRUNTIME)
    // ORT 运行时对象全部藏在实现体内部，避免头文件泄漏大依赖。
    Ort::Env env{ORT_LOGGING_LEVEL_WARNING, "rk3588_audio"};
    std::unique_ptr<Ort::Session> session;
    Ort::SessionOptions session_options;
    std::string input_name;
    std::string output_name;
#endif
};

AudioInferencer::AudioInferencer()
    : impl_(new Impl()) {
}

AudioInferencer::~AudioInferencer() = default;

bool AudioInferencer::initialize(const std::string& model_path, std::string* error) {
    impl_->model_path = model_path;
#if !defined(RK3588_HAVE_ONNXRUNTIME)
    if (error != nullptr) {
        *error =
            "onnxruntime headers/libs were not found in the current RK3588 toolchain; "
            "AudioInferencer backend is not available yet";
    }
    impl_->ready = false;
    return false;
#else
    try {
        // 当前音频模型较小，先固定单线程执行，减少板端额外调度开销。
        impl_->session_options.SetIntraOpNumThreads(1);
        impl_->session_options.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_ENABLE_EXTENDED);
        impl_->session.reset(new Ort::Session(impl_->env, model_path.c_str(), impl_->session_options));

        Ort::AllocatorWithDefaultOptions allocator;
        {
            Ort::AllocatedStringPtr name = impl_->session->GetInputNameAllocated(0, allocator);
            impl_->input_name = name.get() != nullptr ? name.get() : "";
        }
        {
            Ort::AllocatedStringPtr name = impl_->session->GetOutputNameAllocated(0, allocator);
            impl_->output_name = name.get() != nullptr ? name.get() : "";
        }
        if (impl_->input_name.empty() || impl_->output_name.empty()) {
            if (error != nullptr) {
                *error = "onnxruntime session has empty input/output name";
            }
            impl_->session.reset();
            impl_->ready = false;
            return false;
        }

        impl_->ready = true;
        return true;
    } catch (const std::exception& ex) {
        if (error != nullptr) {
            *error = std::string("onnxruntime initialize failed: ") + ex.what();
        }
        impl_->session.reset();
        impl_->ready = false;
        return false;
    }
#endif
}

bool AudioInferencer::is_ready() const {
    return impl_ != nullptr && impl_->ready;
}

bool AudioInferencer::classify(const AudioFeatureTensor& feature,
                               AudioClassificationResult* result,
                               std::string* error) const {
    if (result == nullptr) {
        if (error != nullptr) {
            *error = "audio classification result output is null";
        }
        return false;
    }

    if (impl_ == nullptr || !impl_->ready) {
        if (error != nullptr) {
            *error = "audio inferencer is not initialized";
        }
        return false;
    }

#if !defined(RK3588_HAVE_ONNXRUNTIME)
    if (error != nullptr) {
        *error = "audio inferencer backend is not available";
    }
    return false;
#else
    try {
        // 模型输入固定为 [N, C, Mels, Frames]。
        std::array<std::int64_t, 4> input_shape = {
            static_cast<std::int64_t>(feature.batch),
            static_cast<std::int64_t>(feature.channels),
            static_cast<std::int64_t>(feature.mel_bins),
            static_cast<std::int64_t>(feature.frames),
        };

        Ort::MemoryInfo memory_info = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
        Ort::Value input_tensor = Ort::Value::CreateTensor<float>(
            memory_info,
            const_cast<float*>(feature.data.data()),
            feature.data.size(),
            input_shape.data(),
            input_shape.size());

        const char* input_names[] = {impl_->input_name.c_str()};
        const char* output_names[] = {impl_->output_name.c_str()};
        std::vector<Ort::Value> outputs =
            impl_->session->Run(Ort::RunOptions{nullptr}, input_names, &input_tensor, 1, output_names, 1);
        if (outputs.empty() || !outputs[0].IsTensor()) {
            if (error != nullptr) {
                *error = "onnxruntime returned empty/non-tensor output";
            }
            return false;
        }

        float* logits = outputs[0].GetTensorMutableData<float>();
        Ort::TensorTypeAndShapeInfo shape_info = outputs[0].GetTensorTypeAndShapeInfo();
        std::vector<std::int64_t> shape = shape_info.GetShape();
        std::size_t element_count = 1;
        for (std::size_t i = 0; i < shape.size(); ++i) {
            element_count *= static_cast<std::size_t>(std::max<std::int64_t>(shape[i], 1));
        }
        if (element_count < 3) {
            if (error != nullptr) {
                *error = "onnxruntime output element count is too small";
            }
            return false;
        }

        float max_logit = logits[0];
        for (int index = 1; index < 3; ++index) {
            max_logit = std::max(max_logit, logits[index]);
        }

        // 对三分类 logits 手动做 softmax，得到稳定可解释的概率。
        float exp_sum = 0.0f;
        for (int index = 0; index < 3; ++index) {
            result->probabilities[index] = std::exp(logits[index] - max_logit);
            exp_sum += result->probabilities[index];
        }
        exp_sum = std::max(exp_sum, 1e-8f);
        for (int index = 0; index < 3; ++index) {
            result->probabilities[index] /= exp_sum;
        }

        int best_index = 0;
        for (int index = 1; index < 3; ++index) {
            if (result->probabilities[index] > result->probabilities[best_index]) {
                best_index = index;
            }
        }

        // 类别索引与 AudioLabelKind 枚举顺序保持一致。
        result->label = static_cast<AudioLabelKind>(best_index);
        result->score = result->probabilities[best_index];
        return true;
    } catch (const std::exception& ex) {
        if (error != nullptr) {
            *error = std::string("onnxruntime classify failed: ") + ex.what();
        }
        return false;
    }
#endif
}
