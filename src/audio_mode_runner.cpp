#include "audio_mode_runner.h"

#include "audio_capture.h"
#include "audio_feature_extractor.h"
#include "audio_inferencer.h"
#include "audio_pipeline_types.h"
#include "audio_ring_buffer.h"
#include "audio_wav_loader.h"

#include <algorithm>
#include <array>
#include <fstream>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <sstream>
#include <string>
#include <unistd.h>
#include <vector>

namespace {

// 独立音频模式种类：Python 基线、C++ 文件验证、实时采音。
enum class AudioModeKind {
    kNone,
    kVerifyFilePython,
    kVerifyFileCpp,
    kRealtime,
};

// 独立音频模式运行时参数集合。
struct AudioModeOptions {
    AudioModeKind mode = AudioModeKind::kNone;
    std::string model_path;
    std::string audio_path;
    std::string python_bin = "python3";
    std::string script_root;
    std::string device_name = "default";
    std::string save_window_csv_path;
    int chunk_frames = 1600;
    int log_interval = 10;
};

// 解析正整数参数，避免引入额外转换依赖。
bool parse_positive_int(const char* text, int* value) {
    if (!text || !*text || !value) {
        return false;
    }
    int parsed = 0;
    for (const char* p = text; *p; ++p) {
        if (*p < '0' || *p > '9') {
            return false;
        }
        parsed = parsed * 10 + static_cast<int>(*p - '0');
    }
    *value = parsed;
    return true;
}

// 给命令行参数做最小转义，供拼接 Python/ffmpeg 命令使用。
std::string quote_arg(const std::string& value) {
    std::string out = "\"";
    for (size_t i = 0; i < value.size(); ++i) {
        if (value[i] == '"') {
            out += "\\\"";
        } else {
            out += value[i];
        }
    }
    out += "\"";
    return out;
}

// 获取当前可执行文件所在目录，用于推导默认脚本根路径。
std::string get_executable_dir() {
    char exe_path[4096] = {0};
    ssize_t len = readlink("/proc/self/exe", exe_path, sizeof(exe_path) - 1);
    if (len <= 0) {
        return ".";
    }
    exe_path[len] = '\0';
    std::string path(exe_path);
    size_t pos = path.find_last_of('/');
    if (pos == std::string::npos) {
        return ".";
    }
    return path.substr(0, pos);
}

// 优先读环境变量，否则默认把脚本目录放在可执行文件旁边。
std::string get_default_script_root() {
    const char* env = std::getenv("RK_AUDIO_SCRIPT_ROOT");
    if (env && *env) {
        return env;
    }
    return get_executable_dir() + "/audio_dataset_demo/scripts";
}

// 打印独立音频模式的命令行帮助。
void print_audio_usage() {
    std::cout
        << "Audio modes:\n"
        << "  --audio-verify --model <onnx> --audio <long_audio>\n"
        << "  --audio-verify-cpp --model <onnx> --audio <long_audio>\n"
        << "  --audio-live --model <onnx> [--audio-device <alsa_device>] [--audio-chunk-frames <n>] [--audio-log-interval <n>]\n"
        << "Optional:\n"
        << "  --python-bin <python3_path>\n"
        << "  --script-root <audio_dataset_demo/scripts>\n"
        << "  --audio-device <alsa_device>\n"
        << "  --audio-chunk-frames <frames>\n"
        << "  --audio-log-interval <windows>\n"
        << "  --audio-save-window-csv <path>\n";
}

// 解析所有 --audio-* 独立模式参数。
bool parse_audio_mode_args(int argc, char** argv, AudioModeOptions* options, std::string* error) {
    options->script_root = get_default_script_root();
    for (int i = 1; i < argc; ++i) {
        const std::string arg(argv[i]);
        if (arg == "--audio-verify") {
            options->mode = AudioModeKind::kVerifyFilePython;
        } else if (arg == "--audio-verify-cpp") {
            options->mode = AudioModeKind::kVerifyFileCpp;
        } else if (arg == "--audio-live") {
            options->mode = AudioModeKind::kRealtime;
        } else if (arg == "--model") {
            if (i + 1 >= argc) {
                *error = "--model requires a path";
                return false;
            }
            options->model_path = argv[++i];
        } else if (arg == "--audio") {
            if (i + 1 >= argc) {
                *error = "--audio requires a path";
                return false;
            }
            options->audio_path = argv[++i];
        } else if (arg == "--python-bin") {
            if (i + 1 >= argc) {
                *error = "--python-bin requires a path";
                return false;
            }
            options->python_bin = argv[++i];
        } else if (arg == "--script-root") {
            if (i + 1 >= argc) {
                *error = "--script-root requires a path";
                return false;
            }
            options->script_root = argv[++i];
        } else if (arg == "--audio-device") {
            if (i + 1 >= argc) {
                *error = "--audio-device requires a value";
                return false;
            }
            options->device_name = argv[++i];
        } else if (arg == "--audio-chunk-frames") {
            if (i + 1 >= argc) {
                *error = "--audio-chunk-frames requires a value";
                return false;
            }
            int parsed = 0;
            if (!parse_positive_int(argv[++i], &parsed) || parsed <= 0) {
                *error = "--audio-chunk-frames requires a positive integer";
                return false;
            }
            options->chunk_frames = parsed;
        } else if (arg == "--audio-log-interval") {
            if (i + 1 >= argc) {
                *error = "--audio-log-interval requires a value";
                return false;
            }
            int parsed = 0;
            if (!parse_positive_int(argv[++i], &parsed) || parsed <= 0) {
                *error = "--audio-log-interval requires a positive integer";
                return false;
            }
            options->log_interval = parsed;
        } else if (arg == "--audio-save-window-csv") {
            if (i + 1 >= argc) {
                *error = "--audio-save-window-csv requires a path";
                return false;
            }
            options->save_window_csv_path = argv[++i];
        } else if (arg == "--help" || arg == "-h") {
            print_audio_usage();
            return false;
        }
    }

    if (options->mode == AudioModeKind::kNone) {
        return true;
    }

    if (options->model_path.empty()) {
        *error = "audio mode requires --model <onnx>";
        return false;
    }

    if ((options->mode == AudioModeKind::kVerifyFilePython ||
         options->mode == AudioModeKind::kVerifyFileCpp) &&
        options->audio_path.empty()) {
        *error = "audio verify mode requires --audio <long_audio>";
        return false;
    }
    return true;
}

// 将逐窗结果写成 CSV，便于与 Python 基线逐窗对比。
bool write_window_csv(const std::string& path,
                      const std::vector<std::pair<double, double> >& spans,
                      const std::vector<AudioClassificationResult>& rows) {
    std::ofstream stream(path.c_str(), std::ios::out | std::ios::trunc);
    if (!stream.is_open()) {
        return false;
    }
    stream << "start_sec,end_sec,pred_label,prob_background,prob_excavator_running,prob_breaking_damage\n";
    for (std::size_t i = 0; i < spans.size() && i < rows.size(); ++i) {
        stream << spans[i].first << ","
               << spans[i].second << ","
               << audio_label_to_string(rows[i].label) << ","
               << rows[i].probabilities[0] << ","
               << rows[i].probabilities[1] << ","
               << rows[i].probabilities[2] << "\n";
    }
    return true;
}

// 直接调用现有 Python 脚本，保留一条可信的外部基线验证路径。
int run_audio_verify_python_mode(const AudioModeOptions& options) {
    const std::string script_path = options.script_root + "/run_long_audio_verify_onnx.py";
    std::ostringstream cmd;
    cmd << quote_arg(options.python_bin)
        << " " << quote_arg(script_path)
        << " --cpu-only"
        << " --model " << quote_arg(options.model_path)
        << " --audio " << quote_arg(options.audio_path);

    std::cout << "[audio] running python verify mode\n";
    std::cout << "[audio] script_root=" << options.script_root << "\n";
    std::cout << "[audio] model=" << options.model_path << "\n";
    std::cout << "[audio] audio=" << options.audio_path << "\n";
    std::cout << "[audio] command=" << cmd.str() << "\n";

    return std::system(cmd.str().c_str());
}

// 纯 C++ 前处理 + ONNX Runtime 文件验证模式。
int run_audio_verify_cpp_mode(const AudioModeOptions& options) {
    AudioFrontendConfig config;
    AudioFeatureExtractor extractor(config);
    AudioInferencer inferencer;

    std::string error;
    if (!inferencer.initialize(options.model_path, &error)) {
        std::cerr << "[audio] failed to initialize inferencer: " << error << "\n";
        return 2;
    }

    std::vector<float> audio;
    int sample_rate = 0;
    if (!AudioWavLoader::load_audio_file(options.audio_path, config.sample_rate, &audio, &sample_rate, &error)) {
        std::cerr << "[audio] failed to load audio file: " << error << "\n";
        return 3;
    }
    if (sample_rate != config.sample_rate) {
        std::cerr << "[audio] unexpected sample rate after decode: " << sample_rate
                  << ", expected " << config.sample_rate << "\n";
        return 4;
    }

    const std::size_t window_samples =
        static_cast<std::size_t>(config.window_sec * static_cast<float>(config.sample_rate));
    const std::size_t hop_samples =
        static_cast<std::size_t>(config.hop_sec * static_cast<float>(config.sample_rate));
    if (audio.size() < window_samples || window_samples == 0 || hop_samples == 0) {
        std::cerr << "[audio] audio file is too short for 1s window\n";
        return 5;
    }

    std::array<int, 3> label_counts {{0, 0, 0}};
    std::array<float, 3> prob_sums {{0.0f, 0.0f, 0.0f}};
    std::size_t window_count = 0;
    std::vector<std::pair<double, double> > spans_for_csv;
    std::vector<AudioClassificationResult> rows_for_csv;

    std::cout << "[audio] running C++ verify mode\n";
    std::cout << "[audio] model=" << options.model_path << "\n";
    std::cout << "[audio] audio=" << options.audio_path << "\n";
    std::cout << "[audio] duration_sec="
              << (static_cast<double>(audio.size()) / static_cast<double>(config.sample_rate)) << "\n";

    // 固定 1 秒窗口、0.5 秒步长，对整段音频逐窗评估。
    for (std::size_t start = 0; start + window_samples <= audio.size(); start += hop_samples) {
        const std::size_t end = start + window_samples;
        std::vector<float> window(audio.begin() + static_cast<std::ptrdiff_t>(start),
                                  audio.begin() + static_cast<std::ptrdiff_t>(end));

        AudioFeatureTensor feature;
        error.clear();
        if (!extractor.extract_window(window, &feature, &error)) {
            std::cerr << "[audio] feature extraction failed: " << error << "\n";
            return 6;
        }

        AudioClassificationResult classification;
        error.clear();
        if (!inferencer.classify(feature, &classification, &error)) {
            std::cerr << "[audio] classify failed: " << error << "\n";
            return 7;
        }

        const int label_index = static_cast<int>(classification.label);
        if (label_index >= 0 && label_index < 3) {
            ++label_counts[static_cast<std::size_t>(label_index)];
        }
        for (int index = 0; index < 3; ++index) {
            prob_sums[static_cast<std::size_t>(index)] += classification.probabilities[index];
        }
        ++window_count;
        const double start_sec = static_cast<double>(start) / static_cast<double>(config.sample_rate);
        const double end_sec = static_cast<double>(end) / static_cast<double>(config.sample_rate);
        spans_for_csv.push_back(std::make_pair(start_sec, end_sec));
        rows_for_csv.push_back(classification);

        if (options.log_interval <= 1 || (window_count % static_cast<std::size_t>(options.log_interval)) == 0) {
            std::cout << "[audio][verify-cpp] window=" << window_count
                      << " span=(" << start_sec << "," << end_sec << ")"
                      << " label=" << audio_label_to_string(classification.label)
                      << " score=" << classification.score
                      << " probs={background:" << classification.probabilities[0]
                      << ", excavator_running:" << classification.probabilities[1]
                      << ", breaking_damage:" << classification.probabilities[2] << "}"
                      << "\n";
        }
    }

    // 汇总窗口级标签和平均概率，输出整段音频结论。
    int majority_index = 0;
    for (int index = 1; index < 3; ++index) {
        if (label_counts[static_cast<std::size_t>(index)] > label_counts[static_cast<std::size_t>(majority_index)]) {
            majority_index = index;
        }
    }

    std::cout << "[audio][summary] window_count=" << window_count << "\n";
    std::cout << "[audio][summary] majority_label=" << audio_label_to_string(static_cast<AudioLabelKind>(majority_index))
              << " majority_ratio="
              << (window_count == 0 ? 0.0
                                    : static_cast<double>(label_counts[static_cast<std::size_t>(majority_index)]) /
                                          static_cast<double>(window_count))
              << "\n";
    std::cout << "[audio][summary] window_counts={background:" << label_counts[0]
              << ", excavator_running:" << label_counts[1]
              << ", breaking_damage:" << label_counts[2] << "}\n";
    std::cout << "[audio][summary] mean_probs={background:"
              << (window_count == 0 ? 0.0f : prob_sums[0] / static_cast<float>(window_count))
              << ", excavator_running:"
              << (window_count == 0 ? 0.0f : prob_sums[1] / static_cast<float>(window_count))
              << ", breaking_damage:"
              << (window_count == 0 ? 0.0f : prob_sums[2] / static_cast<float>(window_count))
              << "}\n";
    if (!options.save_window_csv_path.empty()) {
        if (!write_window_csv(options.save_window_csv_path, spans_for_csv, rows_for_csv)) {
            std::cerr << "[audio] failed to write window csv: " << options.save_window_csv_path << "\n";
            return 8;
        }
        std::cout << "[audio][summary] window_csv=" << options.save_window_csv_path << "\n";
    }
    return 0;
}

// 实时采音模式：持续从 ALSA 读取、分窗、提特征并输出推理结果。
int run_audio_live_mode(const AudioModeOptions& options, volatile sig_atomic_t* run_flag) {
    AudioFrontendConfig config;
    AudioCapture capture;
    AudioRingBuffer ring_buffer(static_cast<std::size_t>(config.sample_rate * 4));
    AudioFeatureExtractor extractor(config);
    AudioInferencer inferencer;

    std::string error;
    if (!inferencer.initialize(options.model_path, &error)) {
        std::cerr << "[audio] failed to initialize inferencer: " << error << "\n";
        return 2;
    }

    if (!capture.open(options.device_name, config, &error)) {
        std::cerr << "[audio] failed to open capture device: " << error << "\n";
        return 3;
    }

    const std::size_t window_samples =
        static_cast<std::size_t>(config.window_sec * static_cast<float>(config.sample_rate));
    const std::size_t hop_samples =
        static_cast<std::size_t>(config.hop_sec * static_cast<float>(config.sample_rate));

    if (window_samples == 0 || hop_samples == 0) {
        std::cerr << "[audio] invalid audio frontend configuration\n";
        return 4;
    }

    std::vector<float> chunk;
    std::vector<float> latest_window;
    std::uint64_t sequence_id = 0;
    std::size_t accumulated_since_last_window = 0;
    std::size_t total_samples = 0;

    std::cout << "[audio] running live capture mode\n";
    std::cout << "[audio] device=" << options.device_name << "\n";
    std::cout << "[audio] model=" << options.model_path << "\n";
    std::cout << "[audio] sample_rate=" << config.sample_rate
              << " window_sec=" << config.window_sec
              << " hop_sec=" << config.hop_sec
              << " n_mels=" << config.n_mels << "\n";

    // 与统一主程序保持相同的滑窗节奏，方便调试同一套前处理链。
    while (run_flag == nullptr || *run_flag != 0) {
        error.clear();
        if (!capture.read_frames(static_cast<std::size_t>(std::max(options.chunk_frames, 1)), &chunk, &error)) {
            std::cerr << "[audio] read_frames failed: " << error << "\n";
            return 5;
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
                std::cerr << "[audio] feature extraction failed: " << error << "\n";
                return 6;
            }

            AudioClassificationResult classification;
            error.clear();
            if (!inferencer.classify(feature, &classification, &error)) {
                std::cerr << "[audio] classify failed: " << error << "\n";
                return 7;
            }

            ++sequence_id;
            if (options.log_interval <= 1 || (sequence_id % static_cast<std::uint64_t>(options.log_interval)) == 0) {
                const double end_sec = static_cast<double>(total_samples) / static_cast<double>(config.sample_rate);
                const double start_sec = end_sec - config.window_sec;
                std::cout << "[audio][live] seq=" << sequence_id
                          << " window=(" << start_sec << "," << end_sec << ")"
                          << " feature_shape=" << feature.batch << "x" << feature.channels
                          << "x" << feature.mel_bins << "x" << feature.frames
                          << " label=" << audio_label_to_string(classification.label)
                          << " score=" << classification.score
                          << " probs={background:" << classification.probabilities[0]
                          << ", excavator_running:" << classification.probabilities[1]
                          << ", breaking_damage:" << classification.probabilities[2] << "}"
                          << " ring_size=" << ring_buffer.size()
                          << "\n";
            }
        }
    }

    std::cout << "[audio] live capture stopped\n";
    return 0;
}

}  // namespace

AudioModeRunResult try_run_audio_mode(int argc, char** argv, volatile sig_atomic_t* run_flag) {
    // 先尝试解析独立模式；如果没有命中，就把控制权交还给主程序。
    AudioModeOptions options;
    std::string error;
    if (!parse_audio_mode_args(argc, argv, &options, &error)) {
        if (!error.empty()) {
            std::cerr << "[audio] " << error << "\n";
            print_audio_usage();
            return {true, 1};
        }
        return {false, 0};
    }

    if (options.mode == AudioModeKind::kNone) {
        return {false, 0};
    }

    if (options.mode == AudioModeKind::kVerifyFilePython) {
        return {true, run_audio_verify_python_mode(options)};
    }
    if (options.mode == AudioModeKind::kVerifyFileCpp) {
        return {true, run_audio_verify_cpp_mode(options)};
    }
    if (options.mode == AudioModeKind::kRealtime) {
        return {true, run_audio_live_mode(options, run_flag)};
    }
    return {false, 0};
}
