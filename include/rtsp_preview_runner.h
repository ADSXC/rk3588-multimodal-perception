#pragma once

#include <csignal>

struct RtspPreviewRunResult {
    bool handled = false;
    int exit_code = 0;
};

RtspPreviewRunResult try_run_rtsp_preview_mode(int argc,
                                               char** argv,
                                               volatile sig_atomic_t* run_flag);
