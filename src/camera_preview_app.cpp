#include "camera_preview_app.h"

#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <iostream>
#include <mutex>

#include <sys/mman.h>

#include "app_config.h"

namespace {

// 叠加框绘制时使用的简单 BGR 颜色。
struct OverlayColor {
    std::uint8_t b = 0;
    std::uint8_t g = 0;
    std::uint8_t r = 0;

    OverlayColor() = default;
    OverlayColor(std::uint8_t blue, std::uint8_t green, std::uint8_t red)
        : b(blue), g(green), r(red) {}
};

// 通用整数钳位，防止绘制坐标越界。
int clamp_int(int value, int low, int high) {
    return std::max(low, std::min(high, value));
}

// 在 BGRX 缓冲区内写入单个像素。
void set_bgrx_pixel(std::uint8_t* base, int stride_bytes, int x, int y,
                    const OverlayColor& color) {
    std::uint8_t* px = base + static_cast<std::size_t>(y) * stride_bytes +
                       static_cast<std::size_t>(x) * 4;
    px[0] = color.b;
    px[1] = color.g;
    px[2] = color.r;
    px[3] = 0xff;
}

// 填充矩形，用于绘制状态条和背景块。
void draw_filled_rect(std::uint8_t* base, int width, int height, int stride_bytes,
                      int x1, int y1, int x2, int y2, const OverlayColor& color) {
    x1 = clamp_int(x1, 0, width);
    y1 = clamp_int(y1, 0, height);
    x2 = clamp_int(x2, 0, width);
    y2 = clamp_int(y2, 0, height);
    if (x1 >= x2 || y1 >= y2) {
        return;
    }

    for (int y = y1; y < y2; ++y) {
        for (int x = x1; x < x2; ++x) {
            set_bgrx_pixel(base, stride_bytes, x, y, color);
        }
    }
}

// 绘制矩形边框，用于标记视频检测框。
void draw_rect_outline(std::uint8_t* base, int width, int height, int stride_bytes,
                       int x1, int y1, int x2, int y2, int thickness,
                       const OverlayColor& color) {
    x1 = clamp_int(x1, 0, width - 1);
    y1 = clamp_int(y1, 0, height - 1);
    x2 = clamp_int(x2, 0, width - 1);
    y2 = clamp_int(y2, 0, height - 1);
    if (x1 >= x2 || y1 >= y2) {
        return;
    }

    for (int t = 0; t < thickness; ++t) {
        const int left = clamp_int(x1 + t, 0, width - 1);
        const int right = clamp_int(x2 - t, 0, width - 1);
        const int top = clamp_int(y1 + t, 0, height - 1);
        const int bottom = clamp_int(y2 - t, 0, height - 1);
        if (left >= right || top >= bottom) {
            break;
        }

        for (int x = left; x <= right; ++x) {
            set_bgrx_pixel(base, stride_bytes, x, top, color);
            set_bgrx_pixel(base, stride_bytes, x, bottom, color);
        }
        for (int y = top; y <= bottom; ++y) {
            set_bgrx_pixel(base, stride_bytes, left, y, color);
            set_bgrx_pixel(base, stride_bytes, right, y, color);
        }
    }
}

// 把视频检测结果直接叠到显示缓冲区上，便于现场观察。
void draw_detection_overlay(int fd, std::size_t size_bytes, int width, int height,
                            int stride_bytes, const VideoEventResult& detection_result) {
    if (!detection_result.valid) {
        return;
    }

    void* mapped = mmap(nullptr, size_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (mapped == MAP_FAILED) {
        return;
    }

    auto* pixels = static_cast<std::uint8_t*>(mapped);
    const OverlayColor green{32, 220, 32};
    const OverlayColor red{32, 32, 220};
    const OverlayColor black{0, 0, 0};
    const OverlayColor status_color = detection_result.has_excavator ? green : red;
    const int bar_height = clamp_int(height / 24, 16, 36);

    draw_filled_rect(pixels, width, height, stride_bytes, 0, 0, width, bar_height, black);
    draw_filled_rect(pixels, width, height, stride_bytes, 4, 4,
                     width - 4, bar_height - 4, status_color);

    if (detection_result.has_excavator) {
        const int thickness = clamp_int(width / 320, 2, 5);
        for (const VideoDetection& detection : detection_result.detections) {
            draw_rect_outline(
                pixels, width, height, stride_bytes,
                static_cast<int>(detection.x1),
                static_cast<int>(detection.y1),
                static_cast<int>(detection.x2),
                static_cast<int>(detection.y2),
                thickness, green);
        }
    }

    munmap(mapped, size_bytes);
}

// 这个队列是当前双线程骨架里最关键的“线程边界”。
//
// 采集线程和渲染线程并不直接互相调用，而是通过队列交换 FrameTicket：
// - 采集线程把“哪一帧已经可用”放进队列；
// - 渲染线程把“下一帧该处理谁”从队列里取出来。
//
// 这样做的好处是：
// 1. 两个线程的职责边界非常清楚；
// 2. 后面如果要把渲染线程再拆成“显示支路 + 推理支路”，可以继续沿着队列边界扩展；
// 3. 队列里只存索引和帧号，不搬运图像数据本身，不会引入新的帧拷贝。
// 视频采集线程和显示线程之间的轻量队列。
class FrameTicketQueue {
public:
    explicit FrameTicketQueue(std::size_t capacity) : capacity_(capacity) {}

    // push 在“队列没满”之前会等待。
    //
    // 这里的等待逻辑有三个退出条件：
    // 1. stopped_ 被设置，说明整个应用已经进入停机流程；
    // 2. 队列还没满，可以继续压入新帧；
    // 3. stop_requested 被置位，说明外部已经要求线程尽快退出。
    //
    // 这样可以避免采集线程在队列满时继续盲目取帧，也避免退出时永远卡死。
    bool push(const CameraPreviewApp::FrameTicket& ticket,
              const std::atomic<bool>& stop_requested) {
        std::unique_lock<std::mutex> lock(mutex_);
        not_full_.wait(lock, [this, &stop_requested] {
            return stopped_ || queue_.size() < capacity_ || stop_requested.load();
        });

        if (stopped_ || stop_requested.load()) {
            return false;
        }

        queue_.push_back(ticket);
        not_empty_.notify_one();
        return true;
    }

    // pop 在“队列为空”时会等待。
    //
    // 渲染线程在这里阻塞，直到：
    // - 采集线程真的送来新帧；
    // - 或者应用正在退出，需要从等待中被唤醒。
    bool pop(CameraPreviewApp::FrameTicket& ticket,
             const std::atomic<bool>& stop_requested) {
        std::unique_lock<std::mutex> lock(mutex_);
        not_empty_.wait(lock, [this, &stop_requested] {
            return stopped_ || !queue_.empty() || stop_requested.load();
        });

        if (queue_.empty()) {
            return false;
        }

        ticket = queue_.front();
        queue_.pop_front();
        not_full_.notify_one();
        return true;
    }

    // stop 的作用是“把所有等待中的线程都叫醒”。
    //
    // 仅仅把一个布尔值改成 true 还不够，因为线程可能正睡在条件变量里。
    // 所以这里必须配合 notify_all，确保线程能从 wait 中返回并看到退出条件。
    void stop() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stopped_ = true;
        }
        not_empty_.notify_all();
        not_full_.notify_all();
    }

private:
    std::size_t capacity_;
    std::deque<CameraPreviewApp::FrameTicket> queue_;
    std::mutex mutex_;
    std::condition_variable not_empty_;
    std::condition_variable not_full_;
    bool stopped_ = false;
};

// 视频预处理完成后的推理任务。
struct InferenceTask {
    std::size_t slot_index = 0;
    std::uint64_t frame_number = 0;
};

// 渲染线程和视频推理线程之间的任务队列。
class InferenceTaskQueue {
public:
    explicit InferenceTaskQueue(std::size_t capacity) : capacity_(capacity) {}

    bool push(const InferenceTask& task, const std::atomic<bool>& stop_requested) {
        std::unique_lock<std::mutex> lock(mutex_);
        not_full_.wait(lock, [this, &stop_requested] {
            return stopped_ || queue_.size() < capacity_ || stop_requested.load();
        });

        if (stopped_ || stop_requested.load()) {
            return false;
        }

        queue_.push_back(task);
        not_empty_.notify_one();
        return true;
    }

    bool pop(InferenceTask& task, const std::atomic<bool>& stop_requested) {
        std::unique_lock<std::mutex> lock(mutex_);
        not_empty_.wait(lock, [this, &stop_requested] {
            return stopped_ || !queue_.empty() || stop_requested.load();
        });

        if (queue_.empty()) {
            return false;
        }

        task = queue_.front();
        queue_.pop_front();
        not_full_.notify_one();
        return true;
    }

    void stop() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stopped_ = true;
        }
        not_empty_.notify_all();
        not_full_.notify_all();
    }

private:
    std::size_t capacity_;
    std::deque<InferenceTask> queue_;
    std::mutex mutex_;
    std::condition_variable not_empty_;
    std::condition_variable not_full_;
    bool stopped_ = false;
};

// 当前预览程序只需要一个全局预览队列，所以这里用函数静态对象统一管理。
// 这样既能延迟初始化，也能避免把队列对象作为更多全局变量暴露出去。
// 预览队列用函数静态对象统一管理，避免额外全局初始化问题。
FrameTicketQueue& preview_queue() {
    static FrameTicketQueue queue(2);
    return queue;
}

// 推理任务队列同理，统一由函数静态对象持有。
InferenceTaskQueue& inference_queue() {
    static InferenceTaskQueue queue(3);
    return queue;
}

}  // namespace

// 构造时只绑定配置和长生命周期对象，不在这里做重初始化工作。
CameraPreviewApp::CameraPreviewApp(volatile sig_atomic_t* run_flag,
                                   const VideoDetectionConfig& video_config,
                                   const AudioRuntimeConfig& audio_config)
    : run_flag_(run_flag),
      camera_("/dev/video22"),
      sensor_(std::getenv("RK3588_SENSOR_CTRL_NODE")),
      video_config_(video_config),
      audio_config_(audio_config),
      audio_live_runner_(run_flag, audio_config) {}

// 析构顺序必须是：先停线程，再回收底层资源。
CameraPreviewApp::~CameraPreviewApp() {
    // 析构时先发停止信号，再等待线程结束，最后释放底层资源。
    //
    // 这个顺序很重要：
    // - 如果线程还没退出就先释放 camera_/display_ 等资源，线程可能继续访问无效对象；
    // - 只有线程都结束了，资源释放才是安全的。
    request_stop();

    if (capture_thread_.joinable()) {
        capture_thread_.join();
    }
    if (render_thread_.joinable()) {
        render_thread_.join();
    }
    if (inference_thread_.joinable()) {
        inference_thread_.join();
    }

    camera_.release_buffers();
    release_debug_dmaheap_buffer(debug_buffer_);
    release_inference_buffer_pool();
}

// 统一主程序启动入口：初始化资源、拉起线程、等待收尾。
int CameraPreviewApp::run() {
    std::cout << "=== Starting RK3588 Weston RGB preview ===" << std::endl;

    // 启动线程之前，先把所有“长期资源”准备好。
    // 这样线程一旦启动，就只管使用资源，不用再承担复杂的初始化流程。
    if (!initialize_camera()) {
        return -1;
    }
    if (!initialize_display()) {
        return -1;
    }

    configure_source_format();
    initialize_debug_buffer();

    if (video_config_.enabled) {
        if (!initialize_inference_buffer_pool()) {
            return -1;
        }
    }

    if (video_config_.enabled) {
        video_inferencer_ready_ = video_inferencer_.initialize(video_config_);
        if (!video_inferencer_ready_) {
            std::cerr << "[video] failed to initialize excavator inferencer: "
                      << video_inferencer_.last_error() << std::endl;
        }
    }
    if (audio_config_.enabled) {
        if (!audio_live_runner_.start()) {
            std::cerr << "[audio] failed to start integrated live runner: "
                      << audio_live_runner_.last_error() << std::endl;
            return -1;
        }
    }

    std::cout << "Pipeline started: " << camera_.get_width() << "x" << camera_.get_height()
              << " -> XRGB8888" << std::endl;

    // 当前只有两个线程：
    // - capture_thread_ 负责“生产帧”
    // - render_thread_ 负责“消费帧”
    capture_thread_ = std::thread(&CameraPreviewApp::capture_loop, this);
    render_thread_ = std::thread(&CameraPreviewApp::render_loop, this);
    if (video_inferencer_ready_) {
        inference_thread_ = std::thread(&CameraPreviewApp::inference_loop, this);
    }

    // 主线程本身不参与逐帧处理，主要负责等待子线程结束并协调退出顺序。
    if (capture_thread_.joinable()) {
        capture_thread_.join();
    }

    // 采集线程结束后，主动发一次 stop，确保渲染线程不会还傻等在队列上。
    request_stop();

    if (render_thread_.joinable()) {
        render_thread_.join();
    }
    if (inference_thread_.joinable()) {
        inference_thread_.join();
    }
    audio_live_runner_.stop();
    audio_live_runner_.join();

    std::cout << "Resources released." << std::endl;
    return *run_flag_ ? 0 : -1;
}

// 相机初始化顺序不能乱：协商格式 -> 申请缓冲区 -> 绑定 DMABUF -> stream on。
bool CameraPreviewApp::initialize_camera() {
    // 这部分初始化顺序是经过板端验证的，不能随便交换：
    // 1. init: 协商分辨率和像素格式；
    // 2. alloc_buffers: 为相机申请缓冲区；
    // 3. prepare_v4l2_dmabuf: 把 DMA-BUF 绑定给 V4L2；
    // 4. start_streaming: 最后再 stream on。
    if (!camera_.init(1280, 720, v4l2_fourcc('N', 'V', '1', '2'))) {
        std::cerr << "Failed to initialize camera" << std::endl;
        return false;
    }
    if (!camera_.alloc_buffers(4)) {
        std::cerr << "Failed to allocate camera buffers" << std::endl;
        return false;
    }
    if (!camera_.prepare_v4l2_dmabuf()) {
        std::cerr << "Failed to attach DMABUFs to V4L2" << std::endl;
        return false;
    }
    if (!camera_.start_streaming()) {
        std::cerr << "Failed to start camera streaming" << std::endl;
        return false;
    }
    return true;
}

// 显示尺寸直接跟随相机输出，避免再引入额外缩放路径。
bool CameraPreviewApp::initialize_display() {
    // 显示窗口尺寸直接跟随相机输出尺寸。
    // 这样做最稳妥，因为当前程序的主目标是“稳定显示采集结果”，不是额外再做一层窗口缩放。
    if (!display_.init(camera_.get_width(), camera_.get_height())) {
        std::cerr << "Failed to initialize Weston RGB display" << std::endl;
        return false;
    }
    return true;
}

// 显式环境变量优先；否则使用当前板端验证更稳定的默认格式。
void CameraPreviewApp::configure_source_format() {
    // 如果用户显式指定了源格式，优先信任用户配置。
    // 这是调试 RGA 颜色解释问题时最直接的控制入口。
    const char* explicit_fmt = std::getenv("RK3588_RGA_SRC_FMT");
    if (explicit_fmt != nullptr && *explicit_fmt != '\0') {
        filter_.set_source_format(format_from_name(explicit_fmt));
        std::cout << "[RGA] explicit source format=" << filter_.source_format_name()
                  << std::endl;
        return;
    }

    // 默认仍固定为 NV21。
    // 这是因为当前 IMX415 + AIQ 这套组合里，固定 NV21 比自动探测更稳定。
    filter_.set_source_format(RK_FORMAT_YCrCb_420_SP);
    std::cout << "[RGA] default source format=NV21 (IMX415+AIQ)" << std::endl;
}

// 只在调试模式下申请辅助缓冲区，正常主链不占这部分内存。
void CameraPreviewApp::initialize_debug_buffer() {
    // 辅助缓冲区不是正常预览必需资源，所以按需申请。
    //
    // 只有这两类场景才需要它：
    // 1. compare dump：同时导出更多调试输出；
    // 2. auto source format：探测 NV12 / NV21 时需要额外比较。
    const bool need_debug_buffer = use_compare_dump() || auto_source_format_enabled();
    if (!need_debug_buffer) {
        return;
    }

    if (!alloc_debug_dmaheap_buffer(camera_.get_width(), camera_.get_height(), debug_buffer_)) {
        std::cerr << "[DEBUG] failed to allocate auxiliary buffer" << std::endl;
    }
}

// 固定 3 槽位，供视频预处理和推理线程异步交接。
bool CameraPreviewApp::initialize_inference_buffer_pool() {
    static constexpr std::size_t kInferenceBufferPoolSize = 3;
    inference_buffer_pool_.clear();
    inference_buffer_pool_.resize(kInferenceBufferPoolSize);
    inference_buffer_cursor_ = 0;

    for (std::size_t i = 0; i < inference_buffer_pool_.size(); ++i) {
        if (!alloc_rgb888_dmaheap_buffer(video_config_.input_size,
                                         video_config_.input_size,
                                         inference_buffer_pool_[i].buffer)) {
            std::cerr << "[video] failed to allocate inference rgb888 buffer slot " << i
                      << std::endl;
            release_inference_buffer_pool();
            return false;
        }
        std::cout << "[video][pool] allocated inference slot=" << i
                  << " fd=" << inference_buffer_pool_[i].buffer.fd
                  << " stride=" << inference_buffer_pool_[i].buffer.stride
                  << " size=" << inference_buffer_pool_[i].buffer.size
                  << std::endl;
    }
    return true;
}

void CameraPreviewApp::release_inference_buffer_pool() {
    for (auto& slot : inference_buffer_pool_) {
        release_debug_dmaheap_buffer(slot.buffer);
        slot.state = InferenceSlotState::Free;
        slot.last_frame_number = 0;
        slot.original_width = 0;
        slot.original_height = 0;
    }
    inference_buffer_pool_.clear();
    inference_buffer_cursor_ = 0;
}

// latest-frame-wins：优先找空槽，否则回收最旧的 Ready 槽位。
int CameraPreviewApp::acquire_inference_buffer_slot(std::uint64_t frame_number) {
    if (inference_buffer_pool_.empty()) {
        return -1;
    }

    std::lock_guard<std::mutex> lock(inference_pool_mutex_);
    std::size_t oldest_ready_index = inference_buffer_pool_.size();
    std::uint64_t oldest_ready_frame = 0;
    for (std::size_t attempt = 0; attempt < inference_buffer_pool_.size(); ++attempt) {
        const std::size_t index =
            (inference_buffer_cursor_ + attempt) % inference_buffer_pool_.size();
        InferenceBufferSlot& slot = inference_buffer_pool_[index];
        if (slot.state == InferenceSlotState::Free) {
            slot.state = InferenceSlotState::Ready;
            slot.last_frame_number = frame_number;
            inference_buffer_cursor_ = (index + 1) % inference_buffer_pool_.size();
            return static_cast<int>(index);
        }
        if (slot.state == InferenceSlotState::Ready &&
            (oldest_ready_index == inference_buffer_pool_.size() ||
             slot.last_frame_number < oldest_ready_frame)) {
            oldest_ready_index = index;
            oldest_ready_frame = slot.last_frame_number;
        }
    }

    if (oldest_ready_index != inference_buffer_pool_.size()) {
        InferenceBufferSlot& slot = inference_buffer_pool_[oldest_ready_index];
        std::cout << "[video][pool] recycle stale ready slot=" << oldest_ready_index
                  << " old_frame=" << slot.last_frame_number
                  << " new_frame=" << frame_number << std::endl;
        slot.state = InferenceSlotState::Ready;
        slot.last_frame_number = frame_number;
        slot.original_width = 0;
        slot.original_height = 0;
        inference_buffer_cursor_ = (oldest_ready_index + 1) % inference_buffer_pool_.size();
        return static_cast<int>(oldest_ready_index);
    }

    std::cerr << "[video][pool] no free inference slot at frame=" << frame_number << std::endl;
    return -1;
}

void CameraPreviewApp::release_inference_buffer_slot(std::size_t slot_index,
                                                     std::uint64_t frame_number) {
    std::lock_guard<std::mutex> lock(inference_pool_mutex_);
    if (slot_index >= inference_buffer_pool_.size()) {
        return;
    }
    InferenceBufferSlot& slot = inference_buffer_pool_[slot_index];
    slot.state = InferenceSlotState::Free;
    slot.last_frame_number = frame_number;
    slot.original_width = 0;
    slot.original_height = 0;
}

void CameraPreviewApp::mark_inference_buffer_slot_ready(std::size_t slot_index,
                                                        int original_width,
                                                        int original_height,
                                                        std::uint64_t frame_number) {
    std::lock_guard<std::mutex> lock(inference_pool_mutex_);
    if (slot_index >= inference_buffer_pool_.size()) {
        return;
    }
    InferenceBufferSlot& slot = inference_buffer_pool_[slot_index];
    slot.state = InferenceSlotState::Ready;
    slot.original_width = original_width;
    slot.original_height = original_height;
    slot.last_frame_number = frame_number;
}

// 取最新视频检测结果快照。
VideoEventResult CameraPreviewApp::latest_detection_result() const {
    std::lock_guard<std::mutex> lock(latest_detection_mutex_);
    return latest_detection_result_;
}

// 取最新风险结果快照。
RiskEvent CameraPreviewApp::latest_risk_event() const {
    std::lock_guard<std::mutex> lock(latest_risk_mutex_);
    return latest_risk_event_;
}

// 当前按“最新视频事件 + 最新音频事件”融合，后续可升级成严格时间对齐。
void CameraPreviewApp::update_latest_risk_event(const VideoEventResult& video_result) {
    const VideoEvent video_event = to_video_event(video_result);
    const AudioEvent audio_event = audio_live_runner_.latest_event();
    RiskEvent fused = fuse_risk_event(video_event, audio_event);
    {
        std::lock_guard<std::mutex> lock(latest_risk_mutex_);
        latest_risk_event_ = fused;
    }
    if (!fused.valid || fused.sequence_id == last_logged_risk_sequence_) {
        return;
    }
    last_logged_risk_sequence_ = fused.sequence_id;
    std::cout << "[risk] level=" << fused.level
              << " reason=" << fused.reason
              << " video_frame=" << fused.video_event.frame_number
              << " video_hit=" << (fused.video_event.has_excavator ? 1 : 0)
              << " video_count=" << fused.video_event.detection_count
              << " audio_seq=" << fused.audio_event.sequence_id
              << " audio_label=" << audio_label_to_string(fused.audio_event.label)
              << " audio_score=" << fused.audio_event.score
              << std::endl;
}

// 采集线程只负责取帧并投递票据，不做显示和推理工作。
void CameraPreviewApp::capture_loop() {
    // 采集线程只做两件事：
    // 1. 从 V4L2 取回一帧；
    // 2. 把“哪一帧可用了”通过队列通知渲染线程。
    //
    // 它不做 RGA，不做显示，不做统计，目的就是让职责足够单一。
    while (*run_flag_ && !stop_requested_.load()) {
        int camera_index = -1;
        if (!camera_.get_frame(camera_index)) {
            request_stop();
            break;
        }

        FrameTicket ticket;
        ticket.camera_index = camera_index;
        ticket.frame_number = ++frame_count_;

        // 如果队列已经停机，说明下游不再接收新帧，此时要把刚取到的帧回队。
        if (!preview_queue().push(ticket, stop_requested_)) {
            const bool requeued = camera_.back_frame(camera_index);
            (void)requeued;
            break;
        }
    }
}

// 渲染线程持续消费票据，串起统计、RGA、显示和推理分发。
void CameraPreviewApp::render_loop() {
    // 渲染线程从队列里持续取出 FrameTicket。
    // 只要 pop 成功，就说明有一帧确实已经准备好了，可以沿当前显示链继续处理。
    FrameTicket ticket;
    while (preview_queue().pop(ticket, stop_requested_)) {
        if (!process_one_frame(ticket)) {
            request_stop();
            break;
        }
    }
}

// 视频推理线程只消费预处理完成的槽位，不参与相机和显示调度。
void CameraPreviewApp::inference_loop() {
    InferenceTask task;
    while (inference_queue().pop(task, stop_requested_)) {
        int buffer_fd = -1;
        std::size_t buffer_size = 0;
        int buffer_stride = 0;
        int original_width = 0;
        int original_height = 0;
        {
            std::lock_guard<std::mutex> lock(inference_pool_mutex_);
            if (task.slot_index >= inference_buffer_pool_.size()) {
                continue;
            }

            InferenceBufferSlot& slot = inference_buffer_pool_[task.slot_index];
            if (slot.state != InferenceSlotState::Ready ||
                slot.last_frame_number != task.frame_number) {
                continue;
            }

            slot.state = InferenceSlotState::Processing;
            buffer_fd = slot.buffer.fd;
            buffer_size = slot.buffer.size;
            buffer_stride = static_cast<int>(slot.buffer.stride);
            original_width = slot.original_width;
            original_height = slot.original_height;
        }

        VideoEventResult detection_result = video_inferencer_.infer_from_preprocessed_fd(
            buffer_fd,
            buffer_size,
            video_config_.input_size,
            video_config_.input_size,
            buffer_stride,
            original_width,
            original_height,
            task.frame_number);
        if (detection_result.valid) {
            std::lock_guard<std::mutex> lock(latest_detection_mutex_);
            latest_detection_result_ = detection_result;
        }
        update_latest_risk_event(detection_result);
        release_inference_buffer_slot(task.slot_index, task.frame_number);
    }
}

// 单帧完整处理路径：统计 -> 自动增益 -> RGA -> 显示 -> 推理任务分发。
bool CameraPreviewApp::process_one_frame(const FrameTicket& ticket) {
    // 这里是真正的一帧完整处理链。
    //
    // 当前顺序仍然保持和旧版单线程逻辑一致，只是被放到了渲染线程里：
    // 1. 统计 NV12 数据；
    // 2. 自动增益；
    // 3. 申请一个空闲显示缓冲区；
    // 4. 必要时做源格式探测；
    // 5. 调 RGA 转换；
    // 6. 可选 dump；
    // 7. 回队相机缓冲区；
    // 8. 提交显示。
    const int cam_index = ticket.camera_index;

    const bool need_stats =
        use_compare_dump() || auto_source_format_enabled() || auto_gain_enabled();
    const Nv12Stats nv12_stats =
        need_stats ? collect_nv12_stats(camera_, cam_index) : Nv12Stats{};

    if (use_compare_dump()) {
        analyze_nv12_once(camera_, cam_index, nv12_stats);
    }
    maybe_auto_adjust_gain(sensor_, nv12_stats, ticket.frame_number, gain_state_);

    // 先申请显示缓冲区，再做 RGA。
    // 因为当前显示链的目标就是“把这一帧变成一个可提交的显示 buffer”。
    const int out_index = display_.acquire_free_buffer(run_flag_);
    if (out_index < 0) {
        const bool requeued = camera_.back_frame(cam_index);
        (void)requeued;
        return false;
    }

    maybe_probe_source_format(filter_, camera_, cam_index, display_, debug_buffer_);

    const std::uint32_t dst_stride_bytes = display_.get_buffer_stride_bytes(out_index);
    const int dst_stride_pixels = static_cast<int>(dst_stride_bytes / 4);
    const std::size_t dst_size_bytes = display_.get_buffer_size_bytes(out_index);

    const int result = filter_.prepare_for_display(
        camera_.buffers[cam_index].dbuf_fd, camera_.buffers[cam_index].length,
        camera_.get_width(), camera_.get_height(), static_cast<int>(camera_.get_stride()),
        display_.get_buffer_fd(out_index), dst_size_bytes,
        display_.get_width(), display_.get_height(), dst_stride_pixels);

    VideoEventResult detection_result = latest_detection_result();
    update_latest_risk_event(detection_result);

    if (result >= 0) {
        if (use_compare_dump()) {
            maybe_dump_compare_frame(filter_, camera_, cam_index, display_, out_index,
                                     debug_buffer_);
        } else {
            dump_rgb_frame_once("/mnt/nfs_test/test_camera/frame_rgb_1280x720_xrgb.bin",
                                display_.get_buffer_fd(out_index),
                                display_.get_buffer_size_bytes(out_index));
        }

        if (video_inferencer_ready_) {
            const int slot_index = acquire_inference_buffer_slot(ticket.frame_number);
            if (slot_index >= 0) {
                InferenceBufferSlot& inference_slot =
                    inference_buffer_pool_[static_cast<std::size_t>(slot_index)];
                const int infer_result = filter_.prepare_for_inference(
                    camera_.buffers[cam_index].dbuf_fd,
                    camera_.buffers[cam_index].length,
                    camera_.get_width(),
                    camera_.get_height(),
                    static_cast<int>(camera_.get_stride()),
                    inference_slot.buffer.fd,
                    inference_slot.buffer.size,
                    video_config_.input_size,
                    video_config_.input_size,
                    static_cast<int>(inference_slot.buffer.stride),
                    video_config_.bgr_input);
                if (infer_result >= 0) {
                    mark_inference_buffer_slot_ready(static_cast<std::size_t>(slot_index),
                                                     camera_.get_width(),
                                                     camera_.get_height(),
                                                     ticket.frame_number);
                    InferenceTask inference_task;
                    inference_task.slot_index = static_cast<std::size_t>(slot_index);
                    inference_task.frame_number = ticket.frame_number;
                    if (!inference_queue().push(inference_task,
                                                stop_requested_)) {
                        release_inference_buffer_slot(static_cast<std::size_t>(slot_index),
                                                      ticket.frame_number);
                    }
                } else {
                    release_inference_buffer_slot(static_cast<std::size_t>(slot_index),
                                                  ticket.frame_number);
                }
            }
            draw_detection_overlay(display_.get_buffer_fd(out_index),
                                   display_.get_buffer_size_bytes(out_index),
                                   display_.get_width(),
                                   display_.get_height(),
                                   static_cast<int>(display_.get_buffer_stride_bytes(out_index)),
                                   detection_result);
            if (detection_result.valid && detection_result.has_excavator) {
                std::cout << "[video][hit] frame=" << detection_result.frame_number
                          << " count=" << detection_result.detections.size();
                for (std::size_t i = 0; i < detection_result.detections.size(); ++i) {
                    const VideoDetection& detection = detection_result.detections[i];
                    std::cout << " box" << i
                              << "=(" << detection.x1 << "," << detection.y1
                              << "," << detection.x2 << "," << detection.y2 << ")"
                              << " score=" << detection.score;
                }
                std::cout << std::endl;
            }
        }
    }

    // 不管 RGA 成功还是失败，相机缓冲区最终都必须回队。
    // 否则 V4L2 缓冲区数量会越来越少，最终整条采集链会卡死。
    const bool requeued = camera_.back_frame(cam_index);
    (void)requeued;

    // 这里沿用旧逻辑：如果 RGA 失败，不立刻让应用崩掉，而是允许下一帧继续尝试。
    if (result < 0) {
        return true;
    }

    display_.present_buffer(out_index);
    return true;
}

// 同时唤醒预览队列和推理队列，避免线程在等待中卡死。
void CameraPreviewApp::request_stop() {
    stop_requested_.store(true);
    preview_queue().stop();
    inference_queue().stop();
}
