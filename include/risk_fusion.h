#pragma once

#include "audio_pipeline_types.h"
#include "video_excavator_inferencer.h"

// 把视频检测器原始结果压缩成上层统一使用的 VideoEvent。
VideoEvent to_video_event(const VideoEventResult& result);
// 根据当前最新的视频和音频事件输出一个最小可用的风险事件。
RiskEvent fuse_risk_event(const VideoEvent& video_event, const AudioEvent& audio_event);
