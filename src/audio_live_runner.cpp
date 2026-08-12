#include "audio_live_runner.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <vector>

#include "audio_capture.h"
#include "audio_feature_extractor.h"
#include "audio_inferencer.h"
#include "audio_ring_buffer.h"

namespace {

// 统一命令行参数匹配逻辑，避免各支路重复写 strcmp。
bool matches_arg(const char* arg, const char* expected) {
    return arg != nullptr && expected != nullptr && std::strcmp(arg, expected) == 0;
}

// 消费一个紧随其后的命令行参数值。
bool consume_next(int argc, char** argv, int& index, const char*& value) {
    if (index + 1 >= argc) {
        return false;
    }
    value = argv[++index];
    return value != nullptr && *value != '\0';
}

// 仅解析正整数，用于音频 chunk/log interval 等简单参数。
int parse_positive_int_arg(const char* text, int default_value) {
    if (text == nullptr || *text == '\0') {
        return default_value;
    }

    int value = 0;
    for (int index = 0; text[index] != '\0'; ++index) {
        const char ch = text[index];
        if (ch < '0' || ch > '9') {
            return default_value;
        }
        value = value * 10 + (ch - '0');
    }
    return value > 0 ? value : default_value;
}

}  // namespace

AudioRuntimeConfig parse_audio_runtime_config(int argc, char** argv) {
    AudioRuntimeConfig config;
    for (int index = 1; index < argc; ++index) {
        const char* arg = argv[index];
        const char* value = nullptr;

        if (matches_arg(arg, "--audio-model")) {
            if (!consume_next(argc, argv, index, value)) {
                std::cerr << "[audio] missing value for --audio-model" << std::endl;
                continue;
            }
            config.enabled = true;
            config.model_path = value;
            continue;
        }
        if (matches_arg(arg, "--audio-device")) {
            if (!consume_next(argc, argv, index, value)) {
                std::cerr << "[audio] missing value for --audio-device" << std::endl;
                continue;
            }
            config.device_name = value;
            continue;
        }
        if (matches_arg(arg, "--audio-chunk-frames")) {
            if (!consume_next(argc, argv, index, value)) {
                std::cerr << "[audio] missing value for --audio-chunk-frames" << std::endl;
                continue;
            }
            config.chunk_frames = parse_positive_int_arg(value, config.chunk_frames);
            continue;
        }
        if (matches_arg(arg, "--audio-log-interval")) {
            if (!consume_next(argc, argv, index, value)) {
                std::cerr << "[audio] missing value for --audio-log-interval" << std::endl;
                continue;
            }
            config.log_interval = parse_positive_int_arg(value, config.log_interval);
            continue;
        }
    }
    return config;
}

AudioLiveRunner::AudioLiveRunner(volatile sig_atomic_t* run_flag, const AudioRuntimeConfig& config)
    : run_flag_(run_flag),
      config_(config) {
}

AudioLiveRunner::~AudioLiveRunner() {
    stop();
    join();
}

bool AudioLiveRunner::start() {
    if (!config_.enabled) {
        // 音频功能未启用时，start 视为成功，主程序无需额外分支。
        return true;
    }
    if (config_.model_path.empty()) {
        last_error_ = "audio live runner enabled but model path is empty";
        return false;
    }
    stop_requested_.store(false);
    // 真正的采音和推理都放到后台线程，避免阻塞视频主链。
    worker_ = std::thread(&AudioLiveRunner::thread_main, this);
    started_.store(true);
    return true;
}

void AudioLiveRunner::stop() {
    stop_requested_.store(true);
}

void AudioLiveRunner::join() {
    if (worker_.joinable()) {
        worker_.join();
    }
}

bool AudioLiveRunner::is_running() const {
    return started_.load() && !stop_requested_.load();
}

const std::string& AudioLiveRunner::last_error() const {
    return last_error_;
}

AudioEvent AudioLiveRunner::latest_event() const {
    std::lock_guard<std::mutex> lock(latest_event_mutex_);
    return latest_event_;
}

void AudioLiveRunner::thread_main() {
    // 当前实时链固定使用同一套前端配置，保持和离线验证一致。
    AudioFrontendConfig frontend_config;
    AudioCapture capture;
    AudioRingBuffer ring_buffer(static_cast<std::size_t>(frontend_config.sample_rate * 4));
    AudioFeatureExtractor extractor(frontend_config);
    AudioInferencer inferencer;

    std::string error;
    if (!inferencer.initialize(config_.model_path, &error)) {
        last_error_ = error;
        std::cerr << "[audio] failed to initialize inferencer: " << error << std::endl;
        stop_requested_.store(true);
        return;
    }
    if (!capture.open(config_.device_name, frontend_config, &error)) {
        last_error_ = error;
        std::cerr << "[audio] failed to open capture device: " << error << std::endl;
        stop_requested_.store(true);
        return;
    }

    const std::size_t window_samples =
        static_cast<std::size_t>(frontend_config.window_sec * static_cast<float>(frontend_config.sample_rate));
    const std::size_t hop_samples =
        static_cast<std::size_t>(frontend_config.hop_sec * static_cast<float>(frontend_config.sample_rate));

    std::vector<float> chunk;
    std::vector<float> latest_window;
    std::uint64_t sequence_id = 0;
    std::size_t accumulated_since_last_window = 0;
    std::size_t total_samples = 0;

    std::cout << "[audio] integrated live runner started"
              << " device=" << config_.device_name
              << " model=" << config_.model_path
              << " sample_rate=" << frontend_config.sample_rate
              << " window_sec=" << frontend_config.window_sec
              << " hop_sec=" << frontend_config.hop_sec
              << std::endl;

    // 采用 1 秒窗、0.5 秒 hop 的滑窗策略，持续产生最新音频事件。
    while (!stop_requested_.load() && (run_flag_ == nullptr || *run_flag_ != 0)) {
        error.clear();
        if (!capture.read_frames(static_cast<std::size_t>(std::max(config_.chunk_frames, 1)), &chunk, &error)) {
            last_error_ = error;
            std::cerr << "[audio] read_frames failed: " << error << std::endl;
            stop_requested_.store(true);
            break;
        }
        if (chunk.empty()) {
            continue;
        }

        ring_buffer.push_samples(chunk.data(), chunk.size());
        accumulated_since_last_window += chunk.size();
        total_samples += chunk.size();

        while (ring_buffer.size() >= window_samples && accumulated_since_last_window >= hop_samples) {
            accumulated_since_last_window -= hop_samples;
            if (!ring_buffer.copy_latest(window_samples, &latest_window)) {
                break;
            }

            AudioFeatureTensor feature;
            error.clear();
            if (!extractor.extract_window(latest_window, &feature, &error)) {
                last_error_ = error;
                std::cerr << "[audio] feature extraction failed: " << error << std::endl;
                stop_requested_.store(true);
                break;
            }

            AudioClassificationResult classification;
            error.clear();
            if (!inferencer.classify(feature, &classification, &error)) {
                last_error_ = error;
                std::cerr << "[audio] classify failed: " << error << std::endl;
                stop_requested_.store(true);
                break;
            }

            ++sequence_id;
            // 事件时间戳直接按累计采样点回推，避免依赖外部时钟。
            const double end_sec =
                static_cast<double>(total_samples) / static_cast<double>(frontend_config.sample_rate);
            const double start_sec = end_sec - frontend_config.window_sec;

            AudioEvent event;
            event.valid = true;
            event.sequence_id = sequence_id;
            event.start_sec = start_sec;
            event.end_sec = end_sec;
            event.label = classification.label;
            event.score = classification.score;
            for (int i = 0; i < 3; ++i) {
                event.probabilities[static_cast<std::size_t>(i)] = classification.probabilities[i];
            }
            {
                // 只保留“最近一次”事件，统一主程序按 latest-event 模式消费。
                std::lock_guard<std::mutex> lock(latest_event_mutex_);
                latest_event_ = event;
            }

            if (config_.log_interval <= 1 ||
                (sequence_id % static_cast<std::uint64_t>(config_.log_interval)) == 0) {
                // 定期输出窗口级日志，便于实时观察现场音频分类趋势。
                std::cout << "[audio][live] seq=" << sequence_id
                          << " window=(" << start_sec << "," << end_sec << ")"
                          << " label=" << audio_label_to_string(classification.label)
                          << " score=" << classification.score
                          << " probs={background:" << classification.probabilities[0]
                          << ", excavator_running:" << classification.probabilities[1]
                          << ", breaking_damage:" << classification.probabilities[2] << "}"
                          << std::endl;
            }
        }
    }

    capture.close();
    started_.store(false);
    std::cout << "[audio] integrated live runner stopped" << std::endl;
}
