#include "app_config.h"

// 运行期配置实现文件：
// 统一处理环境变量读取，避免业务代码分散依赖 getenv。

#include <array>
#include <cstddef>
#include <cstdlib>
#include <cstring>

#include "rga_filter.h"

namespace {

// 这里手写一个简单的十进制解析器，避免把宿主机 glibc 的新符号引入到目标程序里。
// 只支持最常见的 [+|-]123 形式；一旦格式非法就回退到默认值。
// 手写十进制整数解析，避免把宿主机新 glibc 符号引入目标程序。
int parse_decimal_int(const char* text, int default_value) {
    if (text == nullptr || *text == '\0') {
        return default_value;
    }

    bool negative = false;
    std::size_t index = 0;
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

// 可读字符串与内部 RGA 格式常量的映射表。
struct FormatMapping {
    const char* name;
    int format;
};

constexpr std::array<FormatMapping, 4> kFormatMappings{{
    {"NV12", RK_FORMAT_YCbCr_420_SP},
    {"NV21", RK_FORMAT_YCrCb_420_SP},
    {"NV16", RK_FORMAT_YCbCr_422_SP},
    {"NV61", RK_FORMAT_YCrCb_422_SP},
}};

}  // namespace

// 读取布尔环境变量。
bool env_enabled(const char* name, bool default_value) {
    const char* env = std::getenv(name);
    if (env == nullptr || *env == '\0') {
        return default_value;
    }

    return std::strcmp(env, "0") != 0 &&
           std::strcmp(env, "false") != 0 &&
           std::strcmp(env, "FALSE") != 0;
}

// 读取十进制整数环境变量。
int env_int(const char* name, int default_value) {
    const char* env = std::getenv(name);
    if (env == nullptr || *env == '\0') {
        return default_value;
    }

    return parse_decimal_int(env, default_value);
}

// 各个功能开关统一从这里导出，避免上层重复写 getenv 逻辑。
bool use_gbm_test_pattern() {
    return env_enabled("RK3588_GBM_TEST_PATTERN", false);
}

bool use_compare_dump() {
    return env_enabled("RK3588_COMPARE_DUMP", false);
}

bool auto_gain_enabled() {
    return env_enabled("RK3588_AUTO_GAIN", true);
}

bool auto_source_format_enabled() {
    return env_enabled("RK3588_AUTO_SRC_FMT", false);
}

// 由可读字符串转成内部 RGA 格式枚举。
int format_from_name(const char* name) {
    if (name == nullptr || *name == '\0') {
        return RK_FORMAT_YCbCr_420_SP;
    }

    for (const auto& mapping : kFormatMappings) {
        if (std::strcmp(mapping.name, name) == 0) {
            return mapping.format;
        }
    }
    return RK_FORMAT_YCbCr_420_SP;
}

// 由内部 RGA 格式枚举转回可读字符串。
const char* format_name(int format) {
    for (const auto& mapping : kFormatMappings) {
        if (mapping.format == format) {
            return mapping.name;
        }
    }
    return "UNKNOWN";
}
