#include "gbm_test_pattern_runner.h"

// 独立显示链测试模式实现：
// 不接相机，只验证 Weston + GBM + dmabuf 显示路径是否正常。

#include <cstdint>
#include <iostream>
#include <unistd.h>

#include "frame_analyzer.h"
#include "drm_display.h"

// 最小测试模式：取空闲缓冲区 -> 填充测试图案 -> 提交显示。
int run_gbm_test_pattern_mode(volatile sig_atomic_t* run_flag) {
    std::cout << "=== Starting RK3588 Weston GBM test pattern ===" << std::endl;

    DrmDisplay display;
    if (!display.init(1280, 720)) {
        std::cerr << "Failed to initialize Weston GBM test display" << std::endl;
        return -1;
    }

    uint32_t frame = 0;
    // 这个路径故意保持最小化，只做取缓冲、填测试图、提交显示。
    // 它不依赖相机和 RGA，主要用于验证 Weston + GBM + dmabuf 显示链是否正常。
    // 这里故意不依赖相机和 RGA，只保留最小显示闭环。
    while (*run_flag) {
        const int out_index = display.acquire_free_buffer(run_flag);
        if (out_index < 0) {
            break;
        }
        if (!display.fill_test_pattern(out_index, frame++)) {
            break;
        }
        dump_rgb_frame_once("/mnt/nfs_test/test_camera/frame_rgb_1280x720_xrgb.bin",
                            display.get_buffer_fd(out_index),
                            display.get_buffer_size_bytes(out_index));
        display.present_buffer(out_index);
        usleep(33000);
    }

    std::cout << "Resources released." << std::endl;
    return *run_flag ? 0 : -1;
}
