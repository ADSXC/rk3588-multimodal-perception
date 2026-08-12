#include "audio_capture.h"

#include <algorithm>
#include <cstdint>
#include <vector>

#if defined(RK3588_HAVE_ALSA)
#include <alsa/asoundlib.h>
#endif

struct AudioCapture::Impl {
#if defined(RK3588_HAVE_ALSA)
    // ALSA PCM 采集句柄。
    snd_pcm_t* handle = nullptr;
#endif
    // 保留当前打开设备时使用的前端配置，便于后续读取时保持一致。
    AudioFrontendConfig config;
};

AudioCapture::AudioCapture()
    : impl_(new Impl()) {
}

AudioCapture::~AudioCapture() {
    close();
    delete impl_;
    impl_ = nullptr;
}

bool AudioCapture::open(const std::string& device_name,
                        const AudioFrontendConfig& config,
                        std::string* error) {
    // 每次 open 前都先清理旧句柄，避免重复打开同一设备。
    close();
    impl_->config = config;

#if !defined(RK3588_HAVE_ALSA)
    (void)device_name;
    if (error != nullptr) {
        *error = "ALSA headers/libs are not enabled in current build";
    }
    return false;
#else
    // 当前固定使用 16-bit、单声道、阻塞读取，足够覆盖实时音频主链需求。
    int status = snd_pcm_open(&impl_->handle, device_name.c_str(), SND_PCM_STREAM_CAPTURE, 0);
    if (status < 0) {
        if (error != nullptr) {
            *error = std::string("snd_pcm_open failed: ") + snd_strerror(status);
        }
        impl_->handle = nullptr;
        return false;
    }

    status = snd_pcm_set_params(impl_->handle,
                                SND_PCM_FORMAT_S16_LE,
                                SND_PCM_ACCESS_RW_INTERLEAVED,
                                1,
                                static_cast<unsigned int>(config.sample_rate),
                                1,
                                500000);
    if (status < 0) {
        if (error != nullptr) {
            *error = std::string("snd_pcm_set_params failed: ") + snd_strerror(status);
        }
        close();
        return false;
    }
    return true;
#endif
}

void AudioCapture::close() {
#if defined(RK3588_HAVE_ALSA)
    if (impl_ != nullptr && impl_->handle != nullptr) {
        // 先丢弃当前流，再关闭底层句柄，避免残留阻塞状态。
        snd_pcm_drop(impl_->handle);
        snd_pcm_close(impl_->handle);
        impl_->handle = nullptr;
    }
#endif
}

bool AudioCapture::is_open() const {
#if defined(RK3588_HAVE_ALSA)
    return impl_ != nullptr && impl_->handle != nullptr;
#else
    return false;
#endif
}

bool AudioCapture::read_frames(std::size_t frame_count,
                               std::vector<float>* pcm,
                               std::string* error) {
    if (pcm == nullptr) {
        if (error != nullptr) {
            *error = "pcm output is null";
        }
        return false;
    }

#if !defined(RK3588_HAVE_ALSA)
    if (error != nullptr) {
        *error = "ALSA headers/libs are not enabled in current build";
    }
    return false;
#else
    // 先按 S16 原始样本读取，再统一归一化成 float PCM。
    if (impl_ == nullptr || impl_->handle == nullptr) {
        if (error != nullptr) {
            *error = "audio capture device is not open";
        }
        return false;
    }

    std::vector<std::int16_t> raw(frame_count, 0);
    snd_pcm_sframes_t read_count = snd_pcm_readi(impl_->handle, raw.data(), frame_count);
    if (read_count < 0) {
        // 常见 underrun/overrun 先走 ALSA 恢复流程，再决定是否报错。
        read_count = snd_pcm_recover(impl_->handle, static_cast<int>(read_count), 1);
    }
    if (read_count < 0) {
        if (error != nullptr) {
            *error = std::string("snd_pcm_readi failed: ") + snd_strerror(static_cast<int>(read_count));
        }
        return false;
    }

    pcm->assign(static_cast<std::size_t>(read_count), 0.0f);
    for (std::size_t i = 0; i < static_cast<std::size_t>(read_count); ++i) {
        // S16 归一化到 [-1, 1]，和后续特征提取约定保持一致。
        (*pcm)[i] = static_cast<float>(raw[i]) / 32768.0f;
    }
    return true;
#endif
}
