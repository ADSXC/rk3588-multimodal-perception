#ifndef DRM_DISPLAY_H
#define DRM_DISPLAY_H

#include <csignal>

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

// 显示输出封装：
// 负责连接 Wayland/Weston、创建窗口、维护显示缓冲区，并把上游准备好的 dmabuf 提交到屏幕。
class DrmDisplay {
public:
    // 单个显示缓冲区的运行期状态。
    struct BufferState;

    explicit DrmDisplay(const std::string& wayland_display = "");
    ~DrmDisplay();

    // 初始化 Wayland/Weston 显示链，并建立缓冲区池。
    bool init(int width, int height);

    // 获取一个当前空闲的显示缓冲区索引；若都忙则等待 compositor 释放。
    int acquire_free_buffer(volatile sig_atomic_t* run_flag);

    int get_buffer_fd(int index) const;
    uint32_t get_buffer_stride_bytes(int index) const;
    size_t get_buffer_size_bytes(int index) const;
    int get_width() const { return width_; }
    int get_height() const { return height_; }

    // 用测试图案覆盖某个显示缓冲区，便于判断问题在上游图像链还是显示链。
    bool fill_test_pattern(int index, uint32_t frame);

    // 把指定缓冲区提交给 Wayland compositor 显示。
    void present_buffer(int index);

    // wl_buffer release 回调入口：收到 compositor 释放通知后，把缓冲区标回空闲。
    void handle_buffer_release(BufferState& buffer);

    // 以下 on_xxx 是 Wayland C 回调转发到 C++ 成员函数的入口。
    void on_xdg_configure();
    void on_xdg_close();
    void on_dmabuf_modifier(uint32_t format, uint64_t modifier);
    void on_feedback_done();
    void on_feedback_format_table(int fd, uint32_t size);
    void on_feedback_main_device(const std::vector<uint8_t>& device);
    void on_feedback_tranche_done();
    void on_feedback_tranche_target_device(const std::vector<uint8_t>& device);
    void on_feedback_tranche_formats(const std::vector<uint16_t>& indices);
    void on_feedback_tranche_flags(uint32_t flags);
    void bind_global(uint32_t id, const char* interface, uint32_t version);

private:
    // 建立 Wayland 连接并绑定所需的全局对象。
    bool setup_wayland();

    // 创建 surface / xdg shell 窗口，并等待首次 configure。
    bool create_window();

    // 向 compositor 请求 dmabuf feedback，便于调试格式和 modifier 能力。
    void request_dmabuf_feedback();

    // 创建指定数量的显示缓冲区。
    bool allocate_buffers(int count);

    // 为单个显示缓冲区创建 wl_buffer 包装。
    bool create_dmabuf_buffer(BufferState& buffer, int index);

    // 统一释放 Wayland / GBM / dmabuf 相关资源。
    void destroy_wayland();

    // 非阻塞处理一次已经到达的 Wayland 事件。
    void dispatch_pending();

    // 处理一次 Wayland 事件分发；block=true 时允许阻塞等待。
    bool dispatch_once(bool block);

    // 解析环境变量传入的 DRM FOURCC 覆盖值。
    uint32_t parse_drm_format_override(const char* fourcc) const;

    // 下面三个函数主要用于日志格式化。
    std::string format_fourcc_to_string(uint32_t format) const;
    std::string device_bytes_to_string(const std::vector<uint8_t>& device) const;
    std::string modifier_to_string(uint64_t modifier) const;

    // 用户指定的 Wayland display 名；为空时使用系统默认值。
    std::string requested_wayland_display_;

    // 显示逻辑尺寸。
    int width_;
    int height_;

    // 显示缓冲区的像素格式、stride 和总大小。
    uint32_t drm_format_;
    uint32_t stride_;
    size_t buffer_size_;

    // 运行期状态位。
    bool running_;
    bool wait_for_configure_;
    bool dmabuf_format_ready_;
    bool use_direct_display_;
    bool use_y_invert_;
    bool use_gbm_;
    bool use_gbm_import_fd_;
    int gbm_fd_;

    // Wayland / GBM 句柄。这里统一用 void* 收敛第三方类型依赖。
    void* wl_display_;
    void* wl_registry_;
    void* wl_compositor_;
    void* wl_surface_;
    void* xdg_wm_base_;
    void* xdg_surface_;
    void* xdg_toplevel_;
    void* fullscreen_shell_;
    void* dmabuf_;
    void* dmabuf_feedback_;
    void* direct_display_;
    void* gbm_device_;

    // dmabuf feedback 解析过程中的临时缓存。
    std::vector<uint8_t> feedback_table_bytes_;
    std::vector<uint8_t> feedback_main_device_;
    std::vector<uint8_t> feedback_tranche_target_device_;
    std::vector<uint16_t> feedback_tranche_indices_;
    uint32_t feedback_tranche_flags_;

    // 当前显示模块维护的循环缓冲区池。
    std::vector<BufferState> buffers_;
};

#endif
