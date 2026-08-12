#pragma once

#include <string>
#include <vector>

// 音频文件加载器：优先直读 WAV，必要时借助 ffmpeg 转换其它格式。
class AudioWavLoader {
public:
    // 直接读取 PCM S16 WAV，并输出单声道 float 波形。
    static bool load_mono_16bit_pcm(const std::string& path,
                                    std::vector<float>* samples,
                                    int* sample_rate,
                                    std::string* error);
    // 统一入口：WAV 直接读取，其它格式先转成目标采样率的临时 WAV。
    static bool load_audio_file(const std::string& path,
                                int target_sample_rate,
                                std::vector<float>* samples,
                                int* sample_rate,
                                std::string* error);
};
