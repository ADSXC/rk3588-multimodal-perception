#include <csignal>

#include "audio_live_runner.h"
#include "audio_mode_runner.h"
#include "app_config.h"
#include "camera_preview_app.h"
#include "gbm_test_pattern_runner.h"
#include "rtsp_preview_runner.h"
#include "video_mode_runner.h"

namespace {

volatile sig_atomic_t g_running = 1;

void signal_handler(int) {
    g_running = 0;
}

class SignalHandlerInstaller {
public:
    SignalHandlerInstaller() {
        struct sigaction action {};
        action.sa_handler = signal_handler;
        sigemptyset(&action.sa_mask);
        action.sa_flags = 0;
        sigaction(SIGINT, &action, nullptr);
    }
};

}  // namespace

int main(int argc, char** argv) {
    SignalHandlerInstaller signal_installer;
    (void)signal_installer;

    AudioModeRunResult audio_mode = try_run_audio_mode(argc, argv, &g_running);
    if (audio_mode.handled) {
        return audio_mode.exit_code;
    }

    RtspPreviewRunResult rtsp_mode = try_run_rtsp_preview_mode(argc, argv, &g_running);
    if (rtsp_mode.handled) {
        return rtsp_mode.exit_code;
    }

    if (use_gbm_test_pattern()) {
        return run_gbm_test_pattern_mode(&g_running);
    }

    const VideoDetectionConfig video_config = parse_video_detection_config(argc, argv);
    const AudioRuntimeConfig audio_config = parse_audio_runtime_config(argc, argv);
    CameraPreviewApp app(&g_running, video_config, audio_config);
    return app.run();
}
