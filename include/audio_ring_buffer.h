#pragma once

#include <algorithm>
#include <cstddef>
#include <vector>

class AudioRingBuffer {
public:
    AudioRingBuffer() = default;

    explicit AudioRingBuffer(std::size_t capacity) {
        reset(capacity);
    }

    void reset(std::size_t capacity) {
        data_.assign(capacity, 0.0f);
        capacity_ = capacity;
        size_ = 0;
        write_index_ = 0;
    }

    std::size_t capacity() const { return capacity_; }
    std::size_t size() const { return size_; }
    bool empty() const { return size_ == 0; }

    void push_samples(const float* samples, std::size_t count) {
        if (capacity_ == 0 || samples == nullptr || count == 0) {
            return;
        }
        for (std::size_t i = 0; i < count; ++i) {
            data_[write_index_] = samples[i];
            write_index_ = (write_index_ + 1) % capacity_;
            if (size_ < capacity_) {
                ++size_;
            }
        }
    }

    bool copy_latest(std::size_t count, std::vector<float>* out) const {
        if (out == nullptr || count == 0 || count > size_ || capacity_ == 0) {
            return false;
        }
        out->assign(count, 0.0f);
        const std::size_t start = (write_index_ + capacity_ - count) % capacity_;
        const std::size_t first_chunk = std::min(count, capacity_ - start);
        std::copy_n(data_.begin() + static_cast<std::ptrdiff_t>(start),
                    static_cast<std::ptrdiff_t>(first_chunk),
                    out->begin());
        if (first_chunk < count) {
            std::copy_n(data_.begin(),
                        static_cast<std::ptrdiff_t>(count - first_chunk),
                        out->begin() + static_cast<std::ptrdiff_t>(first_chunk));
        }
        return true;
    }

private:
    std::vector<float> data_;
    std::size_t capacity_ = 0;
    std::size_t size_ = 0;
    std::size_t write_index_ = 0;
};
