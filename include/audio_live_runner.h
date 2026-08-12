#pragma once

#include <atomic>
#include <csignal>
#include <mutex>
#include <string>
#include <thread>

#include "audio_pipeline_types.h"

// 统一主程序里音频常驻线程的运行参数。
struct AudioRuntimeConfig {
    bool enabled = false;
    std::string model_path;
    std::string device_name = "default";
    int chunk_frames = 1600;
    int log_interval = 10;
};

// 从命令行解析音频实时推理相关参数。
AudioRuntimeConfig parse_audio_runtime_config(int argc, char** argv);

// 常驻音频线程封装：采音、分窗、特征提取、ONNX 推理全部在这里完成。
class AudioLiveRunner {
public:
    AudioLiveRunner(volatile sig_atomic_t* run_flag, const AudioRuntimeConfig& config);
    ~AudioLiveRunner();

    AudioLiveRunner(const AudioLiveRunner&) = delete;
    AudioLiveRunner& operator=(const AudioLiveRunner&) = delete;

    // 创建并启动后台音频线程。
    [[nodiscard]] bool start();
    // 请求后台线程尽快停止。
    void stop();
    // 等待后台线程退出。
    void join();
    // 查询逻辑上是否仍处于运行状态。
    [[nodiscard]] bool is_running() const;
    // 获取最近一次错误，便于主程序打印诊断信息。
    [[nodiscard]] const std::string& last_error() const;
    // 读取最近一次成功生成的音频事件快照。
    [[nodiscard]] AudioEvent latest_event() const;

private:
    // 后台线程主循环。
    void thread_main();

    volatile sig_atomic_t* run_flag_ = nullptr;
    AudioRuntimeConfig config_;
    std::atomic<bool> stop_requested_{false};
    std::atomic<bool> started_{false};
    std::thread worker_;
    mutable std::mutex latest_event_mutex_;
    AudioEvent latest_event_;
    std::string last_error_;
};
