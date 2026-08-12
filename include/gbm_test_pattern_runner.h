#ifndef GBM_TEST_PATTERN_RUNNER_H
#define GBM_TEST_PATTERN_RUNNER_H

#include <csignal>

// 独立 GBM 测试图模式入口，用于在不接相机时单独验证显示链。
int run_gbm_test_pattern_mode(volatile sig_atomic_t* run_flag);

#endif
