#ifndef APP_CONFIG_H
#define APP_CONFIG_H

// 环境变量读取工具：
// 把运行期配置从业务模块中抽离出来，避免各处直接散落 getenv。

// 读取布尔环境变量。
// 变量不存在或为空时返回默认值；0/false/FALSE 视为关闭，其余非空值视为开启。
bool env_enabled(const char* name, bool default_value);

// 读取十进制整数环境变量。
// 若变量不存在、为空或格式非法，则返回默认值。
int env_int(const char* name, int default_value);

// 预览程序当前使用的功能开关。
bool use_gbm_test_pattern();
bool use_compare_dump();
bool auto_gain_enabled();
bool auto_source_format_enabled();

// 在可读字符串和内部 RGA 格式常量之间做转换。
int format_from_name(const char* name);
const char* format_name(int format);

#endif
