#include "risk_fusion.h"

#include <algorithm>

VideoEvent to_video_event(const VideoEventResult& result) {
    // 将底层检测结构压缩成上层融合只关心的最小视频语义。
    VideoEvent event;
    event.valid = result.valid;
    event.frame_number = result.frame_number;
    event.has_excavator = result.has_excavator;
    event.detection_count = static_cast<int>(result.detections.size());
    for (const VideoDetection& detection : result.detections) {
        event.max_score = std::max(event.max_score, detection.score);
    }
    return event;
}

RiskEvent fuse_risk_event(const VideoEvent& video_event, const AudioEvent& audio_event) {
    // 当前先做“最新事件融合”的最小版本，后续可升级成严格时间窗对齐。
    RiskEvent risk;
    risk.audio_event = audio_event;
    risk.video_event = video_event;
    risk.sequence_id = std::max(audio_event.sequence_id, video_event.frame_number);

    const bool audio_excavator =
        audio_event.valid && audio_event.label == AudioLabelKind::kExcavatorRunning;
    const bool audio_breaking =
        audio_event.valid && audio_event.label == AudioLabelKind::kBreakingDamage;
    const bool video_excavator = video_event.valid && video_event.has_excavator;

    if (!audio_event.valid && !video_event.valid) {
        // 两边都还没有有效结果时，直接返回空风险事件。
        return risk;
    }

    risk.valid = true;
    // 当前业务规则：双边强命中优先级最高，单边命中退化为 level 1。
    if (video_excavator && audio_breaking) {
        risk.level = 3;
        risk.reason = "video_excavator+audio_breaking_damage";
    } else if (video_excavator && audio_excavator) {
        risk.level = 2;
        risk.reason = "video_excavator+audio_excavator_running";
    } else if (video_excavator) {
        risk.level = 1;
        risk.reason = "video_excavator_only";
    } else if (audio_breaking) {
        risk.level = 1;
        risk.reason = "audio_breaking_damage_only";
    } else if (audio_excavator) {
        risk.level = 1;
        risk.reason = "audio_excavator_running_only";
    } else {
        risk.level = 0;
        risk.reason = "background_only";
    }
    return risk;
}
