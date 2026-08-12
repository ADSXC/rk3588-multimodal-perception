#include "audio_feature_extractor.h"

#include <algorithm>
#include <cmath>

namespace {

// 纯 C++ log-Mel 前处理里用到的常量。
constexpr float kPi = 3.14159265358979323846f;
constexpr float kLogEps = 1e-6f;
constexpr float kStdFloor = 1e-5f;

// 频率与 Mel 标度互转，用于构建滤波器组。
float hz_to_mel(float hz) {
    return 2595.0f * std::log10(1.0f + hz / 700.0f);
}

float mel_to_hz(float mel) {
    return 700.0f * (std::pow(10.0f, mel / 2595.0f) - 1.0f);
}

}  // namespace

AudioFeatureExtractor::AudioFeatureExtractor(const AudioFrontendConfig& config)
    : config_(config) {
    build_mel_filterbank();
}

void AudioFeatureExtractor::build_mel_filterbank() {
    // 滤波器组尺寸固定为 [n_mels, n_fft/2+1]。
    const int n_freqs = config_.n_fft / 2 + 1;
    mel_filterbank_.assign(static_cast<std::size_t>(config_.n_mels * n_freqs), 0.0f);

    const float clamped_f_max = std::min(config_.f_max, static_cast<float>(config_.sample_rate) * 0.5f);
    const float mel_start = hz_to_mel(config_.f_min);
    const float mel_end = hz_to_mel(clamped_f_max);

    std::vector<int> bin_points(static_cast<std::size_t>(config_.n_mels + 2), 0);
    for (int index = 0; index < config_.n_mels + 2; ++index) {
        // 先在线性 Mel 空间均匀取点，再映射回 FFT bin。
        const float alpha = static_cast<float>(index) / static_cast<float>(config_.n_mels + 1);
        const float mel = mel_start + (mel_end - mel_start) * alpha;
        const float hz = mel_to_hz(mel);
        bin_points[static_cast<std::size_t>(index)] =
            static_cast<int>(std::floor((config_.n_fft + 1) * hz / static_cast<float>(config_.sample_rate)));
    }

    for (int mel_index = 1; mel_index <= config_.n_mels; ++mel_index) {
        int left = bin_points[static_cast<std::size_t>(mel_index - 1)];
        int center = bin_points[static_cast<std::size_t>(mel_index)];
        int right = bin_points[static_cast<std::size_t>(mel_index + 1)];
        // 做最小纠偏，避免退化成零宽三角窗。
        if (center <= left) {
            center = left + 1;
        }
        if (right <= center) {
            right = center + 1;
        }

        for (int k = left; k < std::min(center, n_freqs); ++k) {
            const float value = static_cast<float>(k - left) / static_cast<float>(std::max(center - left, 1));
            mel_filterbank_[static_cast<std::size_t>((mel_index - 1) * n_freqs + k)] = value;
        }
        for (int k = center; k < std::min(right, n_freqs); ++k) {
            const float value = static_cast<float>(right - k) / static_cast<float>(std::max(right - center, 1));
            mel_filterbank_[static_cast<std::size_t>((mel_index - 1) * n_freqs + k)] = value;
        }
    }
}

bool AudioFeatureExtractor::extract_window(const std::vector<float>& waveform,
                                           AudioFeatureTensor* feature,
                                           std::string* error) const {
    if (feature == nullptr) {
        if (error != nullptr) {
            *error = "feature output is null";
        }
        return false;
    }

    const int window_samples = static_cast<int>(std::lround(config_.window_sec * config_.sample_rate));
    if (static_cast<int>(waveform.size()) != window_samples) {
        if (error != nullptr) {
            *error = "waveform size does not match configured 1s window";
        }
        return false;
    }

    const int pad = config_.n_fft / 2;
    // 与 librosa center=True 对齐：前后做反射填充。
    std::vector<float> padded(static_cast<std::size_t>(waveform.size() + pad * 2), 0.0f);
    for (int i = 0; i < static_cast<int>(padded.size()); ++i) {
        int source = i - pad;
        while (source < 0 || source >= static_cast<int>(waveform.size())) {
            if (source < 0) {
                source = -source;
            } else {
                source = (static_cast<int>(waveform.size()) - 1) -
                         (source - static_cast<int>(waveform.size()));
            }
        }
        padded[static_cast<std::size_t>(i)] = waveform[static_cast<std::size_t>(source)];
    }

    std::vector<float> hann(static_cast<std::size_t>(config_.win_length), 0.0f);
    for (int i = 0; i < config_.win_length; ++i) {
        // Hann 窗用于抑制分帧边界泄漏。
        hann[static_cast<std::size_t>(i)] =
            0.5f - 0.5f * std::cos((2.0f * kPi * static_cast<float>(i)) /
                                   static_cast<float>(config_.win_length - 1));
    }

    const int max_start = static_cast<int>(padded.size()) - config_.win_length;
    const int frame_count = max_start / config_.hop_length + 1;
    const int n_freqs = config_.n_fft / 2 + 1;
    std::vector<float> mel(static_cast<std::size_t>(config_.n_mels * frame_count), 0.0f);
    std::vector<float> frame(static_cast<std::size_t>(config_.n_fft), 0.0f);
    std::vector<float> power(static_cast<std::size_t>(n_freqs), 0.0f);

    for (int frame_index = 0; frame_index < frame_count; ++frame_index) {
        const int start = frame_index * config_.hop_length;
        std::fill(frame.begin(), frame.end(), 0.0f);
        // 每一帧先乘窗，再进入朴素 DFT 计算。
        for (int i = 0; i < config_.win_length; ++i) {
            frame[static_cast<std::size_t>(i)] =
                padded[static_cast<std::size_t>(start + i)] * hann[static_cast<std::size_t>(i)];
        }

        for (int freq = 0; freq < n_freqs; ++freq) {
            float real_part = 0.0f;
            float imag_part = 0.0f;
            // 这里用直接 DFT 实现，性能不高，但便于板端先验证数值链路。
            for (int n = 0; n < config_.n_fft; ++n) {
                const float angle =
                    -2.0f * kPi * static_cast<float>(freq * n) / static_cast<float>(config_.n_fft);
                real_part += frame[static_cast<std::size_t>(n)] * std::cos(angle);
                imag_part += frame[static_cast<std::size_t>(n)] * std::sin(angle);
            }
            power[static_cast<std::size_t>(freq)] = real_part * real_part + imag_part * imag_part;
        }

        for (int mel_index = 0; mel_index < config_.n_mels; ++mel_index) {
            float accum = 0.0f;
            const float* row = &mel_filterbank_[static_cast<std::size_t>(mel_index * n_freqs)];
            // 将功率谱投影到 Mel 滤波器组，再做对数压缩。
            for (int freq = 0; freq < n_freqs; ++freq) {
                accum += row[freq] * power[static_cast<std::size_t>(freq)];
            }
            mel[static_cast<std::size_t>(mel_index * frame_count + frame_index)] = std::log(accum + kLogEps);
        }
    }

    // 使用整块特征的均值方差标准化，与训练前处理约定保持一致。
    double sum = 0.0;
    for (std::size_t i = 0; i < mel.size(); ++i) {
        sum += static_cast<double>(mel[i]);
    }
    const double mean = sum / static_cast<double>(mel.size());

    double variance_sum = 0.0;
    for (std::size_t i = 0; i < mel.size(); ++i) {
        const double delta = static_cast<double>(mel[i]) - mean;
        variance_sum += delta * delta;
    }
    const double stddev = std::max(std::sqrt(variance_sum / static_cast<double>(mel.size())),
                                   static_cast<double>(kStdFloor));

    for (std::size_t i = 0; i < mel.size(); ++i) {
        mel[i] = static_cast<float>((static_cast<double>(mel[i]) - mean) / stddev);
    }

    // 输出布局按 [1, 1, n_mels, frames] 填充。
    feature->data.swap(mel);
    feature->batch = 1;
    feature->channels = 1;
    feature->mel_bins = config_.n_mels;
    feature->frames = frame_count;
    return true;
}
