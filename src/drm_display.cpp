#include "drm_display.h"

// 显示链实现文件：
// 这里负责 Wayland/Weston 接入、dmabuf 包装、显示缓冲区管理和最终提交。

#include <gbm.h>
#include <drm_fourcc.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/sysmacros.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <sstream>

extern "C" {
#include <wayland-client.h>
#include "fullscreen-shell-unstable-v1-client-protocol.h"
#include "linux-dmabuf-unstable-v1-client-protocol.h"
#include "weston-direct-display-client-protocol.h"
#include "xdg-shell-client-protocol.h"
}

#ifndef DMA_HEAP_IOC_MAGIC
#define DMA_HEAP_IOC_MAGIC 'H'
struct dma_heap_allocation_data {
    __u64 len;
    __u32 fd;
    __u32 fd_flags;
    __u64 heap_flags;
};
#define DMA_HEAP_IOCTL_ALLOC _IOWR(DMA_HEAP_IOC_MAGIC, 0x0, struct dma_heap_allocation_data)
#endif

// 单个显示缓冲区的底层持有物，包括 wl_buffer、dma_fd 和 GBM 句柄。
struct DrmDisplay::BufferState {
    wl_buffer* wayland_buffer = nullptr;
    int dma_fd = -1;
    int index = -1;
    bool busy = false;
    DrmDisplay* owner = nullptr;
    gbm_bo* gbm_bo_handle = nullptr;
    uint32_t stride = 0;
    size_t size = 0;
};

namespace {
// 这一组自由函数属于“Wayland C 回调适配层”。
//
// Wayland 监听器要求使用 C 风格函数指针；而我们的逻辑放在 DrmDisplay 成员函数里。
// 所以这里先用自由函数接住协议回调，再把 data 转回 DrmDisplay* 或 BufferState*，
// 最后转发给真正的 C++ 成员函数处理。
// 把 Wayland 回调里拆开的 32 位高低位重新拼成一个 64 位 modifier。
uint64_t make_u64(uint32_t hi, uint32_t lo) {
    return (static_cast<uint64_t>(hi) << 32) | lo;
}

// wl_buffer 释放回调。
// 当合成器确认某个缓冲区已经不再被占用时，通过 owner 把 busy 标志清掉。
void buffer_release(void* data, wl_buffer* /*buffer*/) {
    auto* state = static_cast<DrmDisplay::BufferState*>(data);
    if (!state || !state->owner) {
        return;
    }
    state->owner->handle_buffer_release(*state);
}

const wl_buffer_listener kBufferListener = {
    buffer_release,
};

// xdg_surface 配置完成回调。
// 这里只做 ack 和状态更新，真正的窗口生命周期仍由 DrmDisplay 管理。
void xdg_surface_configure(void* data, xdg_surface* surface, uint32_t serial) {
    auto* display = static_cast<DrmDisplay*>(data);
    xdg_surface_ack_configure(surface, serial);
    display->on_xdg_configure();
}

const xdg_surface_listener kXdgSurfaceListener = {
    xdg_surface_configure,
};

void xdg_toplevel_configure(void* /*data*/, xdg_toplevel* /*toplevel*/, int32_t /*width*/,
                            int32_t /*height*/, wl_array* /*states*/) {}

// xdg 窗口关闭回调，通知主循环停止等待新缓冲区。
void xdg_toplevel_close(void* data, xdg_toplevel* /*toplevel*/) {
    auto* display = static_cast<DrmDisplay*>(data);
    display->on_xdg_close();
}

const xdg_toplevel_listener kXdgToplevelListener = {
    xdg_toplevel_configure,
    xdg_toplevel_close,
};

// xdg-shell 的 ping/pong 保活回调。
void xdg_wm_base_ping(void* /*data*/, xdg_wm_base* shell, uint32_t serial) {
    xdg_wm_base_pong(shell, serial);
}

const xdg_wm_base_listener kWmBaseListener = {
    xdg_wm_base_ping,
};

void dmabuf_format(void* /*data*/, zwp_linux_dmabuf_v1* /*dmabuf*/, uint32_t /*format*/) {}

// dmabuf modifier 回调。
// 当前工程只关心 compositor 是否接受我们请求的 drm_format_ + INVALID modifier。
void dmabuf_modifier(void* data, zwp_linux_dmabuf_v1* /*dmabuf*/, uint32_t format,
                     uint32_t modifier_hi, uint32_t modifier_lo) {
    auto* display = static_cast<DrmDisplay*>(data);
    display->on_dmabuf_modifier(format, make_u64(modifier_hi, modifier_lo));
}

const zwp_linux_dmabuf_v1_listener kDmabufListener = {
    dmabuf_format,
    dmabuf_modifier,
};

// 注册表回调：发现全局对象后交给 DrmDisplay::bind_global 统一绑定。
void registry_handle_global(void* data, wl_registry* registry, uint32_t id,
                            const char* interface, uint32_t version) {
    auto* display = static_cast<DrmDisplay*>(data);
    (void)registry;
    display->bind_global(id, interface, version);
}

void registry_handle_global_remove(void* /*data*/, wl_registry* /*registry*/, uint32_t /*name*/) {}

const wl_registry_listener kRegistryListener = {
    registry_handle_global,
    registry_handle_global_remove,
};

// 把 wl_array 原样拷贝成字节数组，便于后续日志和解析。
std::vector<uint8_t> copy_array_bytes(wl_array* array) {
    std::vector<uint8_t> out;
    if (!array || array->size == 0 || !array->data) {
        return out;
    }
    const auto* begin = static_cast<const uint8_t*>(array->data);
    out.assign(begin, begin + array->size);
    return out;
}

// 把 wl_array 拷贝成 uint16_t 索引数组，供 dmabuf feedback tranche 使用。
std::vector<uint16_t> copy_array_u16(wl_array* array) {
    std::vector<uint16_t> out;
    if (!array || array->size == 0 || !array->data) {
        return out;
    }
    const auto count = array->size / sizeof(uint16_t);
    const auto* begin = static_cast<const uint16_t*>(array->data);
    out.assign(begin, begin + count);
    return out;
}

void dmabuf_feedback_done(void* data,
                          zwp_linux_dmabuf_feedback_v1* /*feedback*/) {
    static_cast<DrmDisplay*>(data)->on_feedback_done();
}

void dmabuf_feedback_format_table(void* data,
                                  zwp_linux_dmabuf_feedback_v1* /*feedback*/,
                                  int32_t fd, uint32_t size) {
    static_cast<DrmDisplay*>(data)->on_feedback_format_table(fd, size);
}

void dmabuf_feedback_main_device(void* data,
                                 zwp_linux_dmabuf_feedback_v1* /*feedback*/,
                                 wl_array* device) {
    static_cast<DrmDisplay*>(data)->on_feedback_main_device(copy_array_bytes(device));
}

void dmabuf_feedback_tranche_done(void* data,
                                  zwp_linux_dmabuf_feedback_v1* /*feedback*/) {
    static_cast<DrmDisplay*>(data)->on_feedback_tranche_done();
}

void dmabuf_feedback_tranche_target_device(void* data,
                                           zwp_linux_dmabuf_feedback_v1* /*feedback*/,
                                           wl_array* device) {
    static_cast<DrmDisplay*>(data)->on_feedback_tranche_target_device(copy_array_bytes(device));
}

void dmabuf_feedback_tranche_formats(void* data,
                                     zwp_linux_dmabuf_feedback_v1* /*feedback*/,
                                     wl_array* indices) {
    static_cast<DrmDisplay*>(data)->on_feedback_tranche_formats(copy_array_u16(indices));
}

void dmabuf_feedback_tranche_flags(void* data,
                                   zwp_linux_dmabuf_feedback_v1* /*feedback*/,
                                   uint32_t flags) {
    static_cast<DrmDisplay*>(data)->on_feedback_tranche_flags(flags);
}

const zwp_linux_dmabuf_feedback_v1_listener kDmabufFeedbackListener = {
    dmabuf_feedback_done,
    dmabuf_feedback_format_table,
    dmabuf_feedback_main_device,
    dmabuf_feedback_tranche_done,
    dmabuf_feedback_tranche_target_device,
    dmabuf_feedback_tranche_formats,
    dmabuf_feedback_tranche_flags,
};
}  // namespace

// 显示输出对象构造时只初始化状态，不立即连接 Wayland。
// 构造阶段只建立默认状态，不在这里真正连接 Wayland。
// 这样对象可以先被安全创建，把依赖外部环境的操作统一收敛到 init()。
// 构造阶段只建立默认状态，不立即连接 Wayland。
DrmDisplay::DrmDisplay(const std::string& wayland_display)
    : requested_wayland_display_(wayland_display),
      width_(0),
      height_(0),
      drm_format_(DRM_FORMAT_XRGB8888),
      stride_(0),
      buffer_size_(0),
      running_(true),
      wait_for_configure_(false),
      dmabuf_format_ready_(false),
      use_direct_display_(false),
      use_y_invert_(false),
      use_gbm_(false),
      use_gbm_import_fd_(false),
      gbm_fd_(-1),
      wl_display_(nullptr),
      wl_registry_(nullptr),
      wl_compositor_(nullptr),
      wl_surface_(nullptr),
      xdg_wm_base_(nullptr),
      xdg_surface_(nullptr),
      xdg_toplevel_(nullptr),
      fullscreen_shell_(nullptr),
      dmabuf_(nullptr),
      dmabuf_feedback_(nullptr),
      direct_display_(nullptr),
      gbm_device_(nullptr) {}

// 析构阶段统一走 destroy_wayland，集中释放所有 Wayland/GBM 资源。
// 析构阶段统一释放显示系统相关资源。
// 资源销毁顺序由 destroy_wayland() 集中维护，避免分散清理造成遗漏。
// 析构时统一回收 Wayland、dmabuf 和 GBM 资源。
DrmDisplay::~DrmDisplay() {
    destroy_wayland();
}

// xdg configure 到达后，允许 create_window 结束等待。
void DrmDisplay::on_xdg_configure() {
    wait_for_configure_ = false;
}

// compositor 请求关闭窗口时，停止后续运行。
void DrmDisplay::on_xdg_close() {
    running_ = false;
}

// 记录 compositor 是否支持当前 drm_format_。
void DrmDisplay::on_dmabuf_modifier(uint32_t format, uint64_t modifier) {
    if (format == drm_format_ && modifier == DRM_FORMAT_MOD_INVALID) {
        dmabuf_format_ready_ = true;
    }
}

// dmabuf feedback 结束通知，只做日志输出。
void DrmDisplay::on_feedback_done() {
    std::cout << "[DMABUF_FEEDBACK] done" << std::endl;
}

// 读取 compositor 下发的 format table，用于后续打印 tranche 中的格式列表。
void DrmDisplay::on_feedback_format_table(int fd, uint32_t size) {
    feedback_table_bytes_.clear();
    if (fd < 0 || size == 0) {
        std::cout << "[DMABUF_FEEDBACK] format_table empty" << std::endl;
        return;
    }

    void* map = mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);
    if (map == MAP_FAILED) {
        perror("mmap dmabuf feedback table");
        close(fd);
        return;
    }

    const auto* begin = static_cast<const uint8_t*>(map);
    feedback_table_bytes_.assign(begin, begin + size);
    munmap(map, size);
    close(fd);

    const size_t entry_count = feedback_table_bytes_.size() / 16;
    std::cout << "[DMABUF_FEEDBACK] format_table entries=" << entry_count
              << " bytes=" << feedback_table_bytes_.size() << std::endl;
}

// 记录主设备信息，便于排查 dmabuf feedback 来自哪个设备。
void DrmDisplay::on_feedback_main_device(const std::vector<uint8_t>& device) {
    feedback_main_device_ = device;
    std::cout << "[DMABUF_FEEDBACK] main_device=" << device_bytes_to_string(device) << std::endl;
}

// 一整个 tranche 收完后统一打印目标设备、flags 和格式集合。
void DrmDisplay::on_feedback_tranche_done() {
    std::cout << "[DMABUF_FEEDBACK] tranche_done target_device="
              << device_bytes_to_string(feedback_tranche_target_device_)
              << " flags=0x" << std::hex << feedback_tranche_flags_ << std::dec
              << " formats=";
    if (feedback_tranche_indices_.empty()) {
        std::cout << "<none>";
    } else {
        bool first = true;
        for (uint16_t index : feedback_tranche_indices_) {
            const size_t offset = static_cast<size_t>(index) * 16;
            if (offset + 16 > feedback_table_bytes_.size()) {
                continue;
            }
            uint32_t format = 0;
            uint64_t modifier = 0;
            std::memcpy(&format, feedback_table_bytes_.data() + offset, sizeof(format));
            std::memcpy(&modifier, feedback_table_bytes_.data() + offset + 8, sizeof(modifier));
            if (!first) {
                std::cout << ", ";
            }
            first = false;
            std::cout << format_fourcc_to_string(format) << "/" << modifier_to_string(modifier);
        }
    }
    std::cout << std::endl;
    feedback_tranche_target_device_.clear();
    feedback_tranche_indices_.clear();
    feedback_tranche_flags_ = 0;
}

// 记录当前 tranche 对应的目标设备。
void DrmDisplay::on_feedback_tranche_target_device(const std::vector<uint8_t>& device) {
    feedback_tranche_target_device_ = device;
    std::cout << "[DMABUF_FEEDBACK] tranche_target_device="
              << device_bytes_to_string(device) << std::endl;
}

// 记录当前 tranche 引用的 format table 索引。
void DrmDisplay::on_feedback_tranche_formats(const std::vector<uint16_t>& indices) {
    feedback_tranche_indices_ = indices;
    std::cout << "[DMABUF_FEEDBACK] tranche_formats indices=" << indices.size() << std::endl;
}

// 记录当前 tranche 的 flags，例如是否带 scanout 能力。
void DrmDisplay::on_feedback_tranche_flags(uint32_t flags) {
    feedback_tranche_flags_ = flags;
    std::cout << "[DMABUF_FEEDBACK] tranche_flags=0x" << std::hex << flags << std::dec;
    if (flags & ZWP_LINUX_DMABUF_FEEDBACK_V1_TRANCHE_FLAGS_SCANOUT) {
        std::cout << " scanout";
    }
    std::cout << std::endl;
}

// 根据 registry 中发现的全局对象绑定 wl_compositor、xdg_wm_base、dmabuf 等接口。
void DrmDisplay::bind_global(uint32_t id, const char* interface, uint32_t version) {
    auto* registry = static_cast<wl_registry*>(wl_registry_);

    if (std::strcmp(interface, wl_compositor_interface.name) == 0) {
        const uint32_t bind_version = std::min<uint32_t>(version, 4);
        wl_compositor_ = wl_registry_bind(registry, id, &wl_compositor_interface, bind_version);
    } else if (std::strcmp(interface, zwp_fullscreen_shell_v1_interface.name) == 0) {
        fullscreen_shell_ = wl_registry_bind(registry, id, &zwp_fullscreen_shell_v1_interface, 1);
    } else if (std::strcmp(interface, xdg_wm_base_interface.name) == 0) {
        const uint32_t bind_version = std::min<uint32_t>(version, 1);
        xdg_wm_base_ = wl_registry_bind(registry, id, &xdg_wm_base_interface, bind_version);
        xdg_wm_base_add_listener(static_cast<xdg_wm_base*>(xdg_wm_base_), &kWmBaseListener, this);
    } else if (std::strcmp(interface, zwp_linux_dmabuf_v1_interface.name) == 0) {
        const uint32_t bind_version = std::min<uint32_t>(version, 4);
        dmabuf_ = wl_registry_bind(registry, id, &zwp_linux_dmabuf_v1_interface, bind_version);
        zwp_linux_dmabuf_v1_add_listener(static_cast<zwp_linux_dmabuf_v1*>(dmabuf_),
                                         &kDmabufListener, this);
    } else if (std::strcmp(interface, weston_direct_display_v1_interface.name) == 0) {
        direct_display_ = wl_registry_bind(registry, id, &weston_direct_display_v1_interface, 1);
    }
}

// 显示模块总初始化入口。
// 这里会先整理显示相关环境变量和格式参数，再依次完成：
// 1. Wayland 连接；
// 2. 窗口创建；
// 3. dmabuf feedback 请求；
// 4. 显示缓冲区申请。
// init 是显示模块真正的总入口。
//
// 这里先统一解析环境变量和显示参数，再依次完成：
// 1. setup_wayland：接入 Wayland 世界
// 2. create_window：创建 surface / shell 对象
// 3. request_dmabuf_feedback：收集合成器能力信息
// 4. allocate_buffers：准备真正用于显示的缓冲区池
// 显示模块总入口：解析环境变量、接入 Wayland、创建窗口和缓冲区池。
bool DrmDisplay::init(int width, int height) {
    width_ = width;
    height_ = height;
    stride_ = static_cast<uint32_t>((width_ * 4 + 63) & ~63);
    buffer_size_ = static_cast<size_t>(stride_) * height_;

    const char* direct_env = std::getenv("RK3588_USE_DIRECT_DISPLAY");
    use_direct_display_ =
        direct_env && std::strcmp(direct_env, "0") != 0 && std::strcmp(direct_env, "") != 0;
    const char* invert_env = std::getenv("RK3588_Y_INVERT");
    use_y_invert_ =
        invert_env && std::strcmp(invert_env, "0") != 0 && std::strcmp(invert_env, "") != 0;
    const char* gbm_env = std::getenv("RK3588_USE_GBM");
    use_gbm_ = gbm_env && std::strcmp(gbm_env, "0") != 0 && std::strcmp(gbm_env, "") != 0;
    const char* gbm_alloc_env = std::getenv("RK3588_GBM_ALLOC");
    use_gbm_import_fd_ = use_gbm_ && (!gbm_alloc_env || std::strcmp(gbm_alloc_env, "create") != 0);
    const char* format_env = std::getenv("RK3588_DRM_FOURCC");
    if (format_env && std::strlen(format_env) == 4) {
        const uint32_t override_format = parse_drm_format_override(format_env);
        if (override_format != 0) {
            drm_format_ = override_format;
        }
    }

    std::cout << "[Wayland] format=" << std::hex << drm_format_ << std::dec
              << " direct_display=" << (use_direct_display_ ? "on" : "off")
              << " y_invert=" << (use_y_invert_ ? "on" : "off")
              << " allocator="
              << (use_gbm_ ? (use_gbm_import_fd_ ? "gbm_import_fd" : "gbm_create") : "dma_heap")
              << " stride=" << stride_ << std::endl;

    if (!setup_wayland() || !create_window()) {
        return false;
    }

    request_dmabuf_feedback();
    return allocate_buffers(4);
}

// 建立 Wayland 连接并拿到必要全局对象。
// 这里会做两次 roundtrip，确保 registry 里的接口和 dmabuf 能力都已完成发现。
// setup_wayland 负责“发现并绑定显示系统能力”。
//
// 这里最关键的事情有两件：
// 1. 从 registry 中找到 compositor / xdg_wm_base / dmabuf 等全局对象；
// 2. 确认 compositor 至少宣告支持当前 drm_format_。
//
// 如果这一步失败，说明问题还停留在 Wayland 接入层，不是后面的缓冲区显示层。
// 建立 Wayland 连接并绑定 compositor / xdg / dmabuf 等全局对象。
bool DrmDisplay::setup_wayland() {
    if (!requested_wayland_display_.empty()) {
        setenv("WAYLAND_DISPLAY", requested_wayland_display_.c_str(), 1);
    }

    wl_display_ = wl_display_connect(nullptr);
    if (!wl_display_) {
        std::cerr << "wl_display_connect failed" << std::endl;
        return false;
    }

    wl_registry_ = wl_display_get_registry(static_cast<wl_display*>(wl_display_));
    wl_registry_add_listener(static_cast<wl_registry*>(wl_registry_), &kRegistryListener, this);
    wl_display_roundtrip(static_cast<wl_display*>(wl_display_));
    wl_display_roundtrip(static_cast<wl_display*>(wl_display_));

    if (!wl_compositor_ || (!xdg_wm_base_ && !fullscreen_shell_) || !dmabuf_) {
        std::cerr << "Missing required Wayland globals" << std::endl;
        return false;
    }

    if (!dmabuf_format_ready_) {
        std::cerr << "Requested DRM format is not advertised by zwp_linux_dmabuf_v1" << std::endl;
        return false;
    }

    return true;
}

// 创建显示窗口。
// 优先走 fullscreen-shell；如果平台没有这个接口，则退回 xdg-shell 全屏窗口流程。
// create_window 负责把显示能力真正落到一个窗口对象上。
//
// 这里兼容两套协议路径：
// - fullscreen-shell
// - xdg-shell
//
// xdg-shell 路径下必须等待 configure 回调完成，才能说明 compositor 接受了这个 surface。
bool DrmDisplay::create_window() {
    wl_surface_ = wl_compositor_create_surface(static_cast<wl_compositor*>(wl_compositor_));
    if (!wl_surface_) {
        std::cerr << "wl_compositor_create_surface failed" << std::endl;
        return false;
    }

    if (fullscreen_shell_) {
        zwp_fullscreen_shell_v1_present_surface(
            static_cast<zwp_fullscreen_shell_v1*>(fullscreen_shell_),
            static_cast<wl_surface*>(wl_surface_),
            ZWP_FULLSCREEN_SHELL_V1_PRESENT_METHOD_DEFAULT, nullptr);
        wl_surface_commit(static_cast<wl_surface*>(wl_surface_));
    } else {
        xdg_surface_ = xdg_wm_base_get_xdg_surface(static_cast<xdg_wm_base*>(xdg_wm_base_),
                                                   static_cast<wl_surface*>(wl_surface_));
        xdg_surface_add_listener(static_cast<xdg_surface*>(xdg_surface_), &kXdgSurfaceListener, this);
        xdg_toplevel_ = xdg_surface_get_toplevel(static_cast<xdg_surface*>(xdg_surface_));
        xdg_toplevel_add_listener(static_cast<xdg_toplevel*>(xdg_toplevel_), &kXdgToplevelListener,
                                  this);
        xdg_toplevel_set_title(static_cast<xdg_toplevel*>(xdg_toplevel_), "rk3588_camera_zero");
        xdg_toplevel_set_fullscreen(static_cast<xdg_toplevel*>(xdg_toplevel_), nullptr);

        wait_for_configure_ = true;
        wl_surface_commit(static_cast<wl_surface*>(wl_surface_));
        while (wait_for_configure_) {
            if (wl_display_dispatch(static_cast<wl_display*>(wl_display_)) < 0) {
                std::cerr << "wl_display_dispatch failed while waiting for xdg configure" << std::endl;
                return false;
            }
        }
    }

    return true;
}

// 请求 dmabuf feedback，用于诊断 compositor 更偏好的格式和设备。
// dmabuf feedback 不是显示必须条件，但它是非常有价值的调试信息。
//
// 通过它可以知道 compositor 更偏好的：
// - device
// - format
// - modifier
// - tranche flags
//
// 后面如果继续做 direct-display 或更接近零拷贝显示，这部分信息会很关键。
void DrmDisplay::request_dmabuf_feedback() {
    if (!dmabuf_ || !wl_surface_) {
        return;
    }

    if (zwp_linux_dmabuf_v1_get_version(static_cast<zwp_linux_dmabuf_v1*>(dmabuf_)) < 4) {
        std::cout << "[DMABUF_FEEDBACK] zwp_linux_dmabuf_v1 version < 4, feedback unavailable"
                  << std::endl;
        return;
    }

    dmabuf_feedback_ = zwp_linux_dmabuf_v1_get_surface_feedback(
        static_cast<zwp_linux_dmabuf_v1*>(dmabuf_), static_cast<wl_surface*>(wl_surface_));
    if (!dmabuf_feedback_) {
        std::cout << "[DMABUF_FEEDBACK] get_surface_feedback returned null" << std::endl;
        return;
    }

    zwp_linux_dmabuf_feedback_v1_add_listener(
        static_cast<zwp_linux_dmabuf_feedback_v1*>(dmabuf_feedback_), &kDmabufFeedbackListener, this);
    wl_display_roundtrip(static_cast<wl_display*>(wl_display_));
}

// 申请显示输出缓冲区。
// 支持两条路径：
// 1. GBM 路径：可选择 import 现有 CMA fd，或由 gbm 自己创建 bo；
// 2. 纯 dma_heap 路径：直接申请 CMA，然后生成 wl_buffer。
// allocate_buffers 负责建立“可循环复用的显示缓冲区池”。
//
// 当前支持两条路径：
// 1. GBM 路径：创建 gbm_bo，或把现有 CMA fd 导入成 gbm_bo
// 2. 纯 dma_heap 路径：直接申请 CMA fd，再包装成 wl_buffer
//
// 之所以需要缓冲区池，而不是只用一块缓冲区，是因为 compositor 可能仍在使用前一帧。
// 如果没有多缓冲，应用侧和合成器侧很容易互相阻塞。
// 建立循环显示缓冲区池，支持 GBM 和 dma_heap 两条分配路径。
bool DrmDisplay::allocate_buffers(int count) {
    buffers_.assign(count, BufferState{});
    if (use_gbm_) {
        gbm_fd_ = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
        if (gbm_fd_ < 0) {
            perror("open /dev/dri/card0 for gbm");
            return false;
        }

        gbm_device_ = gbm_create_device(gbm_fd_);
        if (!gbm_device_) {
            std::cerr << "gbm_create_device failed" << std::endl;
            close(gbm_fd_);
            gbm_fd_ = -1;
            return false;
        }

        std::cout << "[GBM] device created on /dev/dri/card0" << std::endl;

        int heap_fd = -1;
        if (use_gbm_import_fd_) {
            heap_fd = open("/dev/dma_heap/cma", O_RDWR);
            if (heap_fd < 0) {
                perror("open /dev/dma_heap/cma for gbm import");
                return false;
            }
        }

        for (int i = 0; i < count; ++i) {
            auto& buffer = buffers_[i];
            buffer.owner = this;
            buffer.index = i;

            if (use_gbm_import_fd_) {
                dma_heap_allocation_data data{};
                data.len = buffer_size_;
                data.fd_flags = O_CLOEXEC | O_RDWR;
                if (ioctl(heap_fd, DMA_HEAP_IOCTL_ALLOC, &data) < 0) {
                    perror("DMA_HEAP_IOCTL_ALLOC for gbm import");
                    close(heap_fd);
                    return false;
                }
                buffer.dma_fd = data.fd;
                buffer.stride = stride_;
                buffer.size = buffer_size_;

                gbm_import_fd_data import_data{};
                import_data.fd = buffer.dma_fd;
                import_data.width = static_cast<uint32_t>(width_);
                import_data.height = static_cast<uint32_t>(height_);
                import_data.stride = buffer.stride;
                import_data.format = GBM_FORMAT_XRGB8888;

                buffer.gbm_bo_handle = gbm_bo_import(static_cast<gbm_device*>(gbm_device_),
                                                     GBM_BO_IMPORT_FD,
                                                     &import_data,
                                                     GBM_BO_USE_LINEAR | GBM_BO_USE_RENDERING);
                if (!buffer.gbm_bo_handle) {
                    std::cerr << "gbm_bo_import failed for buffer " << i << std::endl;
                    close(heap_fd);
                    return false;
                }
                std::cout << "[GBM] imported CMA fd " << buffer.dma_fd
                          << " into gbm buffer " << i << std::endl;
            } else {
                buffer.gbm_bo_handle = gbm_bo_create(static_cast<gbm_device*>(gbm_device_),
                                                     static_cast<uint32_t>(width_),
                                                     static_cast<uint32_t>(height_),
                                                     GBM_FORMAT_XRGB8888,
                                                     GBM_BO_USE_LINEAR | GBM_BO_USE_RENDERING);
                if (!buffer.gbm_bo_handle) {
                    std::cerr << "gbm_bo_create failed for buffer " << i << std::endl;
                    if (heap_fd >= 0) {
                        close(heap_fd);
                    }
                    return false;
                }

                const uint32_t bo_stride = gbm_bo_get_stride(buffer.gbm_bo_handle);
                buffer.stride = bo_stride;
                buffer.size = static_cast<size_t>(bo_stride) * height_;
                if (bo_stride != stride_) {
                    std::cout << "[GBM] buffer " << i << " stride " << bo_stride
                              << " differs from expected " << stride_ << std::endl;
                }
                buffer.dma_fd = gbm_bo_get_fd(buffer.gbm_bo_handle);
                if (buffer.dma_fd < 0) {
                    std::cerr << "gbm_bo_get_fd failed for buffer " << i << std::endl;
                    if (heap_fd >= 0) {
                        close(heap_fd);
                    }
                    return false;
                }
            }
            if (!create_dmabuf_buffer(buffer, i)) {
                if (heap_fd >= 0) {
                    close(heap_fd);
                }
                return false;
            }
        }
        if (heap_fd >= 0) {
            close(heap_fd);
        }
        return true;
    }

    const int heap_fd = open("/dev/dma_heap/cma", O_RDWR);
    if (heap_fd < 0) {
        perror("open /dev/dma_heap/cma");
        return false;
    }

    for (int i = 0; i < count; ++i) {
        dma_heap_allocation_data data{};
        data.len = buffer_size_;
        data.fd_flags = O_CLOEXEC | O_RDWR;

        if (ioctl(heap_fd, DMA_HEAP_IOCTL_ALLOC, &data) < 0) {
            perror("DMA_HEAP_IOCTL_ALLOC");
            close(heap_fd);
            return false;
        }

        buffers_[i].owner = this;
        buffers_[i].index = i;
        buffers_[i].dma_fd = data.fd;
        buffers_[i].stride = stride_;
        buffers_[i].size = buffer_size_;
        if (!create_dmabuf_buffer(buffers_[i], i)) {
            close(heap_fd);
            return false;
        }
    }

    close(heap_fd);
    return true;
}

// 为单个 BufferState 创建对应的 wl_buffer。
// 核心步骤是创建 dmabuf params、添加 plane 信息、再立即生成 wl_buffer。
// create_dmabuf_buffer 把一块底层 fd 变成 Wayland 世界里的 wl_buffer。
//
// 这是“内存已经准备好”到“合成器可以接收”的关键转换步骤：
// - 先创建 dmabuf params
// - 再填 plane 信息
// - 最后生成 wl_buffer
// 把底层 dma fd 包装成 compositor 可接收的 wl_buffer。
bool DrmDisplay::create_dmabuf_buffer(BufferState& buffer, int index) {
    auto* params = zwp_linux_dmabuf_v1_create_params(static_cast<zwp_linux_dmabuf_v1*>(dmabuf_));
    if (!params) {
        return false;
    }

    uint32_t flags = 0;
    if (use_y_invert_) {
        flags |= ZWP_LINUX_BUFFER_PARAMS_V1_FLAGS_Y_INVERT;
    }
    if (use_direct_display_ && direct_display_) {
        weston_direct_display_v1_enable(static_cast<weston_direct_display_v1*>(direct_display_), params);
        if (use_y_invert_) {
            flags &= ~ZWP_LINUX_BUFFER_PARAMS_V1_FLAGS_Y_INVERT;
        }
    }

    std::cout << "[Wayland] rgb buffer " << index << " fd=" << buffer.dma_fd
              << " stride=" << buffer.stride << std::endl;
    zwp_linux_buffer_params_v1_add(params, buffer.dma_fd, 0, 0, buffer.stride, 0, 0);

    buffer.wayland_buffer =
        zwp_linux_buffer_params_v1_create_immed(params, width_, height_, drm_format_, flags);
    zwp_linux_buffer_params_v1_destroy(params);

    if (!buffer.wayland_buffer) {
        std::cerr << "Failed to create wl_buffer from RGB dmabuf" << std::endl;
        return false;
    }

    wl_buffer_add_listener(buffer.wayland_buffer, &kBufferListener, &buffer);
    return true;
}

// 获取一个空闲显示缓冲区。
// 如果当前所有缓冲区都忙，就靠 Wayland dispatch 等待 compositor 释放。
// acquire_free_buffer 从缓冲区池里挑一块当前空闲的显示缓冲区。
//
// 如果所有缓冲区都忙，它不会空转，而是：
// - 先处理一次 pending 的 Wayland 事件
// - 必要时阻塞等待 compositor 释放旧缓冲区
// 从缓冲区池里找一块当前空闲的显示 buffer；必要时等待 compositor 释放。
int DrmDisplay::acquire_free_buffer(volatile sig_atomic_t* run_flag) {
    while (running_ && (!run_flag || *run_flag)) {
        dispatch_pending();
        for (auto& buffer : buffers_) {
            if (!buffer.busy) {
                buffer.busy = true;
                return buffer.index;
            }
        }
        if (!dispatch_once(true)) {
            break;
        }
    }
    return -1;
}

// 按索引返回显示缓冲区对应的 dma-buf fd。
int DrmDisplay::get_buffer_fd(int index) const {
    if (index < 0 || static_cast<size_t>(index) >= buffers_.size()) {
        return -1;
    }
    return buffers_[index].dma_fd;
}

// 按索引返回显示缓冲区 stride（字节）。
uint32_t DrmDisplay::get_buffer_stride_bytes(int index) const {
    if (index < 0 || static_cast<size_t>(index) >= buffers_.size()) {
        return 0;
    }
    return buffers_[index].stride;
}

// 按索引返回显示缓冲区总大小（字节）。
size_t DrmDisplay::get_buffer_size_bytes(int index) const {
    if (index < 0 || static_cast<size_t>(index) >= buffers_.size()) {
        return 0;
    }
    return buffers_[index].size;
}

// 在目标缓冲区中填充测试图。
// 如果是 GBM buffer，优先尝试 gbm_bo_map；若失败，再回退到 mmap dma fd。
// fill_test_pattern 是一个纯调试工具函数。
//
// 当显示效果异常时，可以绕过上游图像内容，直接向显示缓冲区写测试图案，
// 从而快速判断问题是在上游图像链，还是在显示提交链。
bool DrmDisplay::fill_test_pattern(int index, uint32_t frame) {
    if (index < 0 || static_cast<size_t>(index) >= buffers_.size()) {
        return false;
    }

    auto& buffer = buffers_[index];
    uint8_t* base = nullptr;
    uint32_t stride = buffer.stride;
    void* map_data = nullptr;
    size_t map_length = static_cast<size_t>(stride) * height_;

    if (buffer.gbm_bo_handle) {
        uint32_t mapped_stride = 0;
        base = static_cast<uint8_t*>(gbm_bo_map(buffer.gbm_bo_handle, 0, 0,
                                                static_cast<uint32_t>(width_),
                                                static_cast<uint32_t>(height_),
                                                GBM_BO_TRANSFER_WRITE,
                                                &mapped_stride, &map_data));
        if (base) {
            stride = mapped_stride;
            map_length = static_cast<size_t>(stride) * height_;
        } else {
            std::cout << "[GBM] gbm_bo_map unavailable for buffer " << index
                      << ", fallback to mmap fd" << std::endl;
        }
    }

    if (!base) {
        void* mapped = mmap(nullptr, map_length, PROT_READ | PROT_WRITE, MAP_SHARED, buffer.dma_fd, 0);
        if (mapped == MAP_FAILED) {
            perror("mmap test pattern");
            return false;
        }
        base = static_cast<uint8_t*>(mapped);
    }

    const uint32_t phase = (frame / 30U) % 4U;
    for (int y = 0; y < height_; ++y) {
        auto* row = reinterpret_cast<uint32_t*>(base + static_cast<size_t>(y) * stride);
        for (int x = 0; x < width_; ++x) {
            uint32_t pixel = 0x00101010;
            const int band = (x * 4) / std::max(width_, 1);
            switch ((band + static_cast<int>(phase)) % 4) {
                case 0: pixel = 0x00ff0000; break;
                case 1: pixel = 0x0000ff00; break;
                case 2: pixel = 0x000000ff; break;
                default: pixel = 0x00ffffff; break;
            }
            row[x] = pixel;
        }
    }

    if (buffer.gbm_bo_handle) {
        gbm_bo_unmap(buffer.gbm_bo_handle, map_data);
    } else {
        munmap(base, map_length);
    }

    return true;
}

// 把一块已经填好的缓冲区提交给 Wayland compositor 显示。
// present_buffer 负责真正的显示提交动作。
//
// 这里不做图像处理，只做：
// - attach
// - damage
// - commit
//
// 从结构上看，这正是显示模块与上游图像处理模块的职责边界。
// 执行一次真正的显示提交：attach + damage + commit。
void DrmDisplay::present_buffer(int index) {
    if (index < 0 || static_cast<size_t>(index) >= buffers_.size()) {
        return;
    }

    auto& buffer = buffers_[index];
    wl_surface_attach(static_cast<wl_surface*>(wl_surface_), buffer.wayland_buffer, 0, 0);
    wl_surface_damage_buffer(static_cast<wl_surface*>(wl_surface_), 0, 0, width_, height_);
    wl_surface_commit(static_cast<wl_surface*>(wl_surface_));
    wl_display_flush(static_cast<wl_display*>(wl_display_));
}

// 被 wl_buffer release 回调调用，把缓冲区重新标记为空闲。
// 当 compositor 通过 wl_buffer release 回调通知“这块缓冲区已不再被使用”时，
// 我们在这里把 busy 标记清掉，让应用后续可以再次复用这块缓冲区。
void DrmDisplay::handle_buffer_release(BufferState& buffer) {
    buffer.busy = false;
}

// 非阻塞处理一次已有的 Wayland 事件，并尽快 flush。
// 非阻塞处理一轮已经挂起的 Wayland 事件，并尽快 flush。
void DrmDisplay::dispatch_pending() {
    if (!wl_display_) {
        return;
    }
    if (wl_display_dispatch_pending(static_cast<wl_display*>(wl_display_)) < 0) {
        running_ = false;
        return;
    }
    wl_display_flush(static_cast<wl_display*>(wl_display_));
}

// 处理一次 Wayland 事件分发；可阻塞，也可只处理 pending 事件。
// 统一封装一次 Wayland 事件分发。
// block=true 时允许等待事件，false 时只处理当前已经到达的事件。
bool DrmDisplay::dispatch_once(bool block) {
    if (!wl_display_) {
        return false;
    }

    int ret = block ? wl_display_dispatch(static_cast<wl_display*>(wl_display_))
                    : wl_display_dispatch_pending(static_cast<wl_display*>(wl_display_));
    if (ret < 0) {
        running_ = false;
        return false;
    }
    wl_display_flush(static_cast<wl_display*>(wl_display_));
    return true;
}

// 解析用户传入的 DRM fourcc 覆盖值。
// 解析用户通过环境变量传入的 DRM FOURCC 覆盖值。
uint32_t DrmDisplay::parse_drm_format_override(const char* fourcc) const {
    if (std::strcmp(fourcc, "XR24") == 0) return DRM_FORMAT_XRGB8888;
    if (std::strcmp(fourcc, "AR24") == 0) return DRM_FORMAT_ARGB8888;
    if (std::strcmp(fourcc, "XB24") == 0) return DRM_FORMAT_XBGR8888;
    if (std::strcmp(fourcc, "AB24") == 0) return DRM_FORMAT_ABGR8888;
    return 0;
}

// 集中释放 Wayland、dmabuf、GBM 和本地缓冲区资源。
// 这里按“先子对象、后父对象”的顺序销毁，避免回调指向悬空对象。
// destroy_wayland 负责统一回收显示模块持有的所有系统资源。
//
// 这里按照“先子对象、后父对象”的顺序销毁，目的是避免：
// - 回调对象还存在，但宿主对象已经被销毁
// - 依赖下层对象的上层句柄被过早释放
// 统一按“先子对象、后父对象”的顺序释放显示系统资源。
void DrmDisplay::destroy_wayland() {
    running_ = false;
    for (auto& buffer : buffers_) {
        buffer.owner = nullptr;
        buffer.busy = false;
        if (buffer.wayland_buffer) {
            wl_buffer_destroy(buffer.wayland_buffer);
            buffer.wayland_buffer = nullptr;
        }
        if (buffer.dma_fd >= 0) {
            close(buffer.dma_fd);
            buffer.dma_fd = -1;
        }
        if (buffer.gbm_bo_handle) {
            gbm_bo_destroy(buffer.gbm_bo_handle);
            buffer.gbm_bo_handle = nullptr;
        }
    }
    buffers_.clear();

    if (xdg_toplevel_) {
        xdg_toplevel_destroy(static_cast<xdg_toplevel*>(xdg_toplevel_));
        xdg_toplevel_ = nullptr;
    }
    if (xdg_surface_) {
        xdg_surface_destroy(static_cast<xdg_surface*>(xdg_surface_));
        xdg_surface_ = nullptr;
    }
    if (wl_surface_) {
        wl_surface_destroy(static_cast<wl_surface*>(wl_surface_));
        wl_surface_ = nullptr;
    }
    if (fullscreen_shell_) {
        zwp_fullscreen_shell_v1_release(static_cast<zwp_fullscreen_shell_v1*>(fullscreen_shell_));
        fullscreen_shell_ = nullptr;
    }
    if (direct_display_) {
        weston_direct_display_v1_destroy(static_cast<weston_direct_display_v1*>(direct_display_));
        direct_display_ = nullptr;
    }
    if (dmabuf_feedback_) {
        zwp_linux_dmabuf_feedback_v1_destroy(
            static_cast<zwp_linux_dmabuf_feedback_v1*>(dmabuf_feedback_));
        dmabuf_feedback_ = nullptr;
    }
    if (dmabuf_) {
        zwp_linux_dmabuf_v1_destroy(static_cast<zwp_linux_dmabuf_v1*>(dmabuf_));
        dmabuf_ = nullptr;
    }
    if (xdg_wm_base_) {
        xdg_wm_base_destroy(static_cast<xdg_wm_base*>(xdg_wm_base_));
        xdg_wm_base_ = nullptr;
    }
    if (wl_registry_) {
        wl_registry_destroy(static_cast<wl_registry*>(wl_registry_));
        wl_registry_ = nullptr;
    }
    if (wl_display_) {
        wl_display_flush(static_cast<wl_display*>(wl_display_));
        wl_display_disconnect(static_cast<wl_display*>(wl_display_));
        wl_display_ = nullptr;
    }
    if (gbm_device_) {
        gbm_device_destroy(static_cast<gbm_device*>(gbm_device_));
        gbm_device_ = nullptr;
    }
    if (gbm_fd_ >= 0) {
        close(gbm_fd_);
        gbm_fd_ = -1;
    }
}

// 把 DRM fourcc 转成 4 字符字符串，方便日志阅读。
// 以下几个小函数主要服务于日志输出，把底层二进制信息变成人更容易读懂的字符串。
std::string DrmDisplay::format_fourcc_to_string(uint32_t format) const {
    std::string out(4, ' ');
    out[0] = static_cast<char>(format & 0xff);
    out[1] = static_cast<char>((format >> 8) & 0xff);
    out[2] = static_cast<char>((format >> 16) & 0xff);
    out[3] = static_cast<char>((format >> 24) & 0xff);
    return out;
}

// 把 Wayland feedback 里的设备字节串格式化成更容易看的字符串。
std::string DrmDisplay::device_bytes_to_string(const std::vector<uint8_t>& device) const {
    if (device.empty()) {
        return "<none>";
    }

    std::ostringstream oss;
    uint64_t raw = 0;
    const size_t copy_size = std::min(device.size(), sizeof(raw));
    std::memcpy(&raw, device.data(), copy_size);
    oss << "0x" << std::hex << raw << std::dec;
    if (copy_size >= sizeof(dev_t)) {
        dev_t dev = 0;
        std::memcpy(&dev, device.data(), sizeof(dev));
        oss << " (major=" << major(dev) << ", minor=" << minor(dev) << ")";
    }
    return oss.str();
}

// 把 modifier 转成字符串，便于日志打印。
std::string DrmDisplay::modifier_to_string(uint64_t modifier) const {
    if (modifier == DRM_FORMAT_MOD_INVALID) {
        return "INVALID";
    }
    std::ostringstream oss;
    oss << "0x" << std::hex << modifier;
    return oss.str();
}
