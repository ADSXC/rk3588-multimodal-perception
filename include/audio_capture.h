#pragma once

#include <cstddef>
#include <string>
#include <vector>

#include "audio_pipeline_types.h"

// ALSA 采音封装，统一输出单声道 float PCM 数据。
class AudioCapture {
public:
    // 仅做轻量初始化，真正打开设备由 open() 完成。
    AudioCapture();
    ~AudioCapture();

    AudioCapture(const AudioCapture&) = delete;
    AudioCapture& operator=(const AudioCapture&) = delete;

    // 按前端配置打开指定采音设备。
    bool open(const std::string& device_name,
              const AudioFrontendConfig& config,
              std::string* error);
    // 关闭当前设备并释放底层句柄。
    void close();
    // 查询设备当前是否处于已打开状态。
    bool is_open() const;

    // 从设备读取指定帧数，并转换为 [-1, 1] 区间的 float PCM。
    bool read_frames(std::size_t frame_count,
                     std::vector<float>* pcm,
                     std::string* error);

private:
    // 用 PImpl 隔离 ALSA 头文件和平台相关实现细节。
    struct Impl;
    Impl* impl_;
};
