#include "audio_wav_loader.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>
#include <vector>

namespace {

// 保证一次性读满指定字节数，简化 RIFF chunk 解析流程。
bool read_exact(std::ifstream& stream, char* buffer, std::streamsize size) {
    stream.read(buffer, size);
    return stream.good();
}

// WAV 头里数值字段都是小端编码，这里显式转换。
std::uint16_t read_le16(const char* data) {
    return static_cast<std::uint16_t>(
        static_cast<unsigned char>(data[0]) |
        (static_cast<unsigned char>(data[1]) << 8));
}

std::uint32_t read_le32(const char* data) {
    return static_cast<std::uint32_t>(
        static_cast<unsigned char>(data[0]) |
        (static_cast<unsigned char>(data[1]) << 8) |
        (static_cast<unsigned char>(data[2]) << 16) |
        (static_cast<unsigned char>(data[3]) << 24));
}

// 给 ffmpeg 命令行参数做最小转义，避免路径中引号破坏命令。
std::string quote_shell_arg(const std::string& value) {
    std::string out = "\"";
    for (std::size_t i = 0; i < value.size(); ++i) {
        if (value[i] == '"') {
            out += "\\\"";
        } else {
            out += value[i];
        }
    }
    out += "\"";
    return out;
}

}  // namespace

bool AudioWavLoader::load_mono_16bit_pcm(const std::string& path,
                                         std::vector<float>* samples,
                                         int* sample_rate,
                                         std::string* error) {
    if (samples == nullptr || sample_rate == nullptr) {
        if (error != nullptr) {
            *error = "wav loader output pointer is null";
        }
        return false;
    }

    std::ifstream stream(path.c_str(), std::ios::binary);
    if (!stream.is_open()) {
        if (error != nullptr) {
            *error = "failed to open wav file: " + path;
        }
        return false;
    }

    char header[12] = {};
    if (!read_exact(stream, header, sizeof(header))) {
        if (error != nullptr) {
            *error = "failed to read wav header: " + path;
        }
        return false;
    }
    if (std::string(header, 4) != "RIFF" || std::string(header + 8, 4) != "WAVE") {
        if (error != nullptr) {
            *error = "unsupported wav container: " + path;
        }
        return false;
    }

    std::uint16_t audio_format = 0;
    std::uint16_t channels = 0;
    std::uint32_t rate = 0;
    std::uint16_t bits_per_sample = 0;
    std::vector<char> pcm_bytes;

    // 逐块扫描 fmt/data，兼容标准 RIFF WAV 结构。
    while (stream.good()) {
        char chunk_header[8] = {};
        if (!read_exact(stream, chunk_header, sizeof(chunk_header))) {
            break;
        }
        const std::string chunk_id(chunk_header, 4);
        const std::uint32_t chunk_size = read_le32(chunk_header + 4);

        if (chunk_id == "fmt ") {
            std::vector<char> fmt(chunk_size);
            if (chunk_size > 0 && !read_exact(stream, fmt.data(), static_cast<std::streamsize>(chunk_size))) {
                if (error != nullptr) {
                    *error = "failed to read fmt chunk: " + path;
                }
                return false;
            }
            if (chunk_size < 16) {
                if (error != nullptr) {
                    *error = "wav fmt chunk too small: " + path;
                }
                return false;
            }
            audio_format = read_le16(fmt.data());
            channels = read_le16(fmt.data() + 2);
            rate = read_le32(fmt.data() + 4);
            bits_per_sample = read_le16(fmt.data() + 14);
        } else if (chunk_id == "data") {
            pcm_bytes.resize(chunk_size);
            if (chunk_size > 0 && !read_exact(stream, pcm_bytes.data(), static_cast<std::streamsize>(chunk_size))) {
                if (error != nullptr) {
                    *error = "failed to read data chunk: " + path;
                }
                return false;
            }
        } else {
            // 其它 chunk 直接跳过，保留对扩展字段的兼容性。
            stream.seekg(chunk_size, std::ios::cur);
        }

        if ((chunk_size & 1U) != 0U) {
            stream.seekg(1, std::ios::cur);
        }
    }

    if (audio_format != 1U || bits_per_sample != 16U || channels == 0U || rate == 0U || pcm_bytes.empty()) {
        if (error != nullptr) {
            *error = "unsupported wav format (need PCM S16): " + path;
        }
        return false;
    }

    const std::size_t sample_count = pcm_bytes.size() / sizeof(std::int16_t);
    const std::int16_t* raw = reinterpret_cast<const std::int16_t*>(pcm_bytes.data());
    const std::size_t frame_count = sample_count / channels;
    samples->assign(frame_count, 0.0f);
    for (std::size_t frame = 0; frame < frame_count; ++frame) {
        // 多声道输入统一折叠成单声道，保证后续前端契约一致。
        float accum = 0.0f;
        for (std::size_t channel = 0; channel < channels; ++channel) {
            const std::size_t index = frame * channels + channel;
            accum += static_cast<float>(raw[index]) / 32768.0f;
        }
        (*samples)[frame] = accum / static_cast<float>(channels);
    }

    *sample_rate = static_cast<int>(rate);
    return true;
}

bool AudioWavLoader::load_audio_file(const std::string& path,
                                     int target_sample_rate,
                                     std::vector<float>* samples,
                                     int* sample_rate,
                                     std::string* error) {
    if (samples == nullptr || sample_rate == nullptr) {
        if (error != nullptr) {
            *error = "audio loader output pointer is null";
        }
        return false;
    }

    const std::size_t suffix_pos = path.find_last_of('.');
    const std::string suffix = (suffix_pos == std::string::npos) ? "" : path.substr(suffix_pos);
    if (suffix == ".wav" || suffix == ".WAV") {
        // WAV 直接走本地解析，不依赖外部 ffmpeg。
        return load_mono_16bit_pcm(path, samples, sample_rate, error);
    }

    // 其它格式先统一转成目标采样率的临时 WAV，再复用同一解析逻辑。
    const std::string temp_wav = "/tmp/rk_audio_verify_cpp.wav";
    std::remove(temp_wav.c_str());
    const std::string cmd =
        "ffmpeg -y -loglevel error -i " + quote_shell_arg(path) +
        " -ar " + std::to_string(target_sample_rate) +
        " -ac 1 -acodec pcm_s16le " + quote_shell_arg(temp_wav);
    const int status = std::system(cmd.c_str());
    if (status != 0) {
        if (error != nullptr) {
            *error = "ffmpeg decode failed for audio file: " + path;
        }
        return false;
    }

    const bool ok = load_mono_16bit_pcm(temp_wav, samples, sample_rate, error);
    std::remove(temp_wav.c_str());
    return ok;
}
