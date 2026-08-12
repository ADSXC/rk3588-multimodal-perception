#ifndef VIDEO_MODE_RUNNER_H
#define VIDEO_MODE_RUNNER_H

#include "video_excavator_inferencer.h"

// 从命令行解析视频检测相关配置，并生成统一的 VideoDetectionConfig。
VideoDetectionConfig parse_video_detection_config(int argc, char** argv);

#endif
