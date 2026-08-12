#include "video_mode_runner.h"

#include <cstring>
#include <iostream>

namespace {

// 统一处理视频命令行参数匹配。
bool matches_arg(const char* arg, const char* expected) {
    return arg != nullptr && expected != nullptr && std::strcmp(arg, expected) == 0;
}

// 读取一个紧随其后的参数值。
bool consume_next(int argc, char** argv, int& index, const char*& value) {
    if (index + 1 >= argc) {
        return false;
    }
    value = argv[++index];
    return value != nullptr && *value != '\0';
}

// 简单整数解析，避免引入额外标准库转换依赖。
int parse_int_arg(const char* text, int default_value) {
    if (text == nullptr || *text == '\0') {
        return default_value;
    }

    bool negative = false;
    int index = 0;
    if (text[index] == '+' || text[index] == '-') {
        negative = (text[index] == '-');
        ++index;
    }
    if (text[index] == '\0') {
        return default_value;
    }

    int value = 0;
    for (; text[index] != '\0'; ++index) {
        const char ch = text[index];
        if (ch < '0' || ch > '9') {
            return default_value;
        }
        value = value * 10 + (ch - '0');
    }
    return negative ? -value : value;
}

// 简单浮点解析，用于阈值类命令行参数。
float parse_float_arg(const char* text, float default_value) {
    if (text == nullptr || *text == '\0') {
        return default_value;
    }

    bool negative = false;
    int index = 0;
    if (text[index] == '+' || text[index] == '-') {
        negative = (text[index] == '-');
        ++index;
    }
    if (text[index] == '\0') {
        return default_value;
    }

    double integer_part = 0.0;
    bool has_integer_digit = false;
    while (text[index] >= '0' && text[index] <= '9') {
        has_integer_digit = true;
        integer_part = integer_part * 10.0 + static_cast<double>(text[index] - '0');
        ++index;
    }

    double fraction_part = 0.0;
    double fraction_scale = 1.0;
    if (text[index] == '.') {
        ++index;
        while (text[index] >= '0' && text[index] <= '9') {
            fraction_part = fraction_part * 10.0 + static_cast<double>(text[index] - '0');
            fraction_scale *= 10.0;
            ++index;
        }
    }

    if (!has_integer_digit && fraction_scale == 1.0) {
        return default_value;
    }
    if (text[index] != '\0') {
        return default_value;
    }

    double value = integer_part + (fraction_part / fraction_scale);
    if (negative) {
        value = -value;
    }
    return static_cast<float>(value);
}

}  // namespace

VideoDetectionConfig parse_video_detection_config(int argc, char** argv) {
    VideoDetectionConfig config;

    // 统一入口：把所有 --excavator-* 参数折叠到一个结构体里。
    for (int index = 1; index < argc; ++index) {
        const char* arg = argv[index];
        if (matches_arg(arg, "--excavator-detect")) {
            config.enabled = true;
            continue;
        }

        const char* value = nullptr;
        if (matches_arg(arg, "--excavator-model")) {
            if (!consume_next(argc, argv, index, value)) {
                std::cerr << "[video] missing value for --excavator-model" << std::endl;
                continue;
            }
            config.enabled = true;
            config.model_path = value;
            continue;
        }
        if (matches_arg(arg, "--excavator-input-size")) {
            if (!consume_next(argc, argv, index, value)) {
                std::cerr << "[video] missing value for --excavator-input-size" << std::endl;
                continue;
            }
            config.input_size = parse_int_arg(value, config.input_size);
            continue;
        }
        if (matches_arg(arg, "--excavator-conf")) {
            if (!consume_next(argc, argv, index, value)) {
                std::cerr << "[video] missing value for --excavator-conf" << std::endl;
                continue;
            }
            config.conf_threshold = parse_float_arg(value, config.conf_threshold);
            continue;
        }
        if (matches_arg(arg, "--excavator-iou")) {
            if (!consume_next(argc, argv, index, value)) {
                std::cerr << "[video] missing value for --excavator-iou" << std::endl;
                continue;
            }
            config.iou_threshold = parse_float_arg(value, config.iou_threshold);
            continue;
        }
        if (matches_arg(arg, "--excavator-cls")) {
            if (!consume_next(argc, argv, index, value)) {
                std::cerr << "[video] missing value for --excavator-cls" << std::endl;
                continue;
            }
            config.target_class = parse_int_arg(value, config.target_class);
            continue;
        }
        if (matches_arg(arg, "--excavator-log-interval")) {
            if (!consume_next(argc, argv, index, value)) {
                std::cerr << "[video] missing value for --excavator-log-interval" << std::endl;
                continue;
            }
            config.log_interval = parse_int_arg(value, config.log_interval);
            continue;
        }
        if (matches_arg(arg, "--excavator-bgr-input")) {
            config.bgr_input = true;
            continue;
        }
    }

    if (!config.enabled) {
        return config;
    }

    if (config.model_path.empty()) {
        // 允许从环境变量兜底，方便板端脚本化启动。
        const char* env = std::getenv("RK3588_EXCAVATOR_MODEL");
        if (env != nullptr && *env != '\0') {
            config.model_path = env;
        }
    }

    if (config.model_path.empty()) {
        std::cerr << "[video] excavator detect enabled but model path is empty. "
                  << "Use --excavator-model <best.rknn> or RK3588_EXCAVATOR_MODEL."
                  << std::endl;
        // 配置不完整时直接关闭视频检测，避免主程序带着空模型路径继续跑。
        config.enabled = false;
    }

    return config;
}
