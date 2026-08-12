#pragma once

#include <csignal>

// 独立音频模式的统一返回值，告诉 main 是否已接管执行。
struct AudioModeRunResult {
    bool handled;
    int exit_code;
};

// 识别并执行 --audio-* 调试模式，避免污染统一主程序入口。
AudioModeRunResult try_run_audio_mode(int argc, char** argv, volatile sig_atomic_t* run_flag);
