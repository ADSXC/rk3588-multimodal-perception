#include "rga_filter.h"

// RGA 处理链实现文件：
// 负责颜色空间转换、推理输入预处理和中间 scratch buffer 管理。

#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <sys/ioctl.h>
#include <unistd.h>

#include "app_config.h"
#include <linux/dma-heap.h>

namespace {

// 创建 RgaFilter 时，先从环境变量读取一次用户偏好的源格式。
//
// 这样做的目的有两个：
// 1. 在板子上调试 NV12 / NV21 时，不需要每次重新编译；
// 2. 如果后续自动探测逻辑已经确定正确格式，仍然可以再覆盖这个默认值。
// 从环境变量读取默认输入格式，便于 NV12/NV21 排查。
int parse_rga_src_format() {
    const char* env = std::getenv("RK3588_RGA_SRC_FMT");
    return format_from_name(env);
}

// 查询目标格式的字节数，用于 scratch buffer 大小计算。
int bytes_per_pixel_for_format(int format) {
    switch (format) {
    case RK_FORMAT_RGB_888:
    case RK_FORMAT_BGR_888:
        return 3;
    case RK_FORMAT_BGRX_8888:
    case RK_FORMAT_XRGB_8888:
    case RK_FORMAT_XBGR_8888:
    case RK_FORMAT_ABGR_8888:
    case RK_FORMAT_ARGB_8888:
        return 4;
    default:
        return 0;
    }
}

// 从 dma_heap/cma 申请一块物理连续缓冲区。
bool alloc_cma_buffer(std::size_t size, int* out_fd) {
    *out_fd = -1;
    int heap_fd = open("/dev/dma_heap/cma", O_RDWR | O_CLOEXEC);
    if (heap_fd < 0) {
        std::perror("open /dev/dma_heap/cma for rga scratch");
        return false;
    }

    dma_heap_allocation_data data{};
    data.len = size;
    data.fd_flags = O_RDWR | O_CLOEXEC;
    if (ioctl(heap_fd, DMA_HEAP_IOCTL_ALLOC, &data) < 0) {
        std::perror("DMA_HEAP_IOCTL_ALLOC for rga scratch");
        close(heap_fd);
        return false;
    }
    close(heap_fd);
    *out_fd = data.fd;
    return true;
}

// 这个小类是一个典型的 RAII 资源守卫，用来接管 importbuffer_fd 产生的 handle。
//
// 如果没有它，prepare_for_display 这种函数一旦在中途 return，
// 很容易漏掉 releasebuffer_handle，久而久之就会造成资源泄漏。
//
// 它放在 .cpp 而不是 .h 里，是因为：
// - 它只是 RgaFilter 的内部实现细节；
// - 外部模块不需要知道它的存在；
// - 不应把这种局部资源守卫暴露到公共接口层。
// RAII 守卫：托管 importbuffer_fd 产生的 RGA handle。
class ImportedBufferHandle {
public:
    ImportedBufferHandle() = default;
    explicit ImportedBufferHandle(rga_buffer_handle_t handle) : handle_(handle) {}

    ImportedBufferHandle(const ImportedBufferHandle&) = delete;
    ImportedBufferHandle& operator=(const ImportedBufferHandle&) = delete;

    ~ImportedBufferHandle() {
        if (handle_ != 0) {
            releasebuffer_handle(handle_);
        }
    }

    [[nodiscard]] rga_buffer_handle_t get() const { return handle_; }

    void reset(rga_buffer_handle_t new_handle = 0) {
        if (handle_ != 0) {
            releasebuffer_handle(handle_);
        }
        handle_ = new_handle;
    }

private:
    rga_buffer_handle_t handle_ = 0;
};

}  // namespace

// 初始化 RGA 运行环境，并记录默认源格式。
RgaFilter::RgaFilter() : source_format_(parse_rga_src_format()) {
    // 初始化 RGA 运行环境。
    // 当前工程里只要 RgaFilter 被创建成功，后续就可以逐帧复用同一套 RGA 上下文。
    if (c_RkRgaInit() < 0) {
        std::cerr << ">>> [RGA] hardware init failed" << std::endl;
        return;
    }

    std::cout << "[RGA] source format=" << source_format_name()
              << " dst format=BGRX8888" << std::endl;
}

// 析构时释放内部 scratch buffer，并反初始化 RGA。
RgaFilter::~RgaFilter() {
    release_scratch_buffer(inference_color_buffer_);
    release_scratch_buffer(inference_rotated_buffer_);
    release_scratch_buffer(inference_resized_buffer_);
    // 与构造阶段的 c_RkRgaInit 配对，释放 RGA 全局资源。
    c_RkRgaDeInit();
}

void RgaFilter::set_source_format(int format) {
    // 给自动探测逻辑或调试逻辑预留的覆盖入口。
    source_format_ = format;
}

const char* RgaFilter::source_format_name() const {
    return format_name(source_format_);
}

// 确保指定 scratch buffer 已存在且尺寸满足本次处理需求。
bool RgaFilter::ensure_scratch_buffer(ScratchBuffer& buffer,
                                      int width,
                                      int height,
                                      int bytes_per_pixel) {
    if (buffer.fd >= 0 && buffer.width == width && buffer.height == height &&
        static_cast<int>(buffer.stride_bytes) == width * bytes_per_pixel) {
        return true;
    }

    release_scratch_buffer(buffer);
    const std::size_t size =
        static_cast<std::size_t>(width) * static_cast<std::size_t>(height) *
        static_cast<std::size_t>(bytes_per_pixel);
    int fd = -1;
    if (!alloc_cma_buffer(size, &fd)) {
        return false;
    }

    buffer.fd = fd;
    buffer.size = size;
    buffer.stride_bytes = static_cast<std::uint32_t>(width * bytes_per_pixel);
    buffer.width = width;
    buffer.height = height;
    return true;
}

void RgaFilter::release_scratch_buffer(ScratchBuffer& buffer) {
    if (buffer.fd >= 0) {
        close(buffer.fd);
        buffer.fd = -1;
    }
    buffer.size = 0;
    buffer.stride_bytes = 0;
    buffer.width = 0;
    buffer.height = 0;
}

// 把 dma-buf fd 封装成 RGA 可消费的 buffer 描述。
rga_buffer_t RgaFilter::wrap_fd_buffer(
    int fd, std::size_t size_bytes, int width, int height, int format,
    int width_stride, int height_stride, rga_buffer_handle_t* out_handle) {
    // 先清零，保证未显式填写的字段处于确定状态。
    rga_buffer_t buffer;
    std::memset(&buffer, 0, sizeof(buffer));

    if (out_handle != nullptr) {
        *out_handle = 0;
    }

    // 优先尝试 importbuffer_fd + wrapbuffer_handle 路径。
    // 这样可以显式拿到 handle，并在函数结束时统一交给 RAII 守卫释放。
    if (fd >= 0 && size_bytes > 0) {
        const auto handle = importbuffer_fd(fd, static_cast<int>(size_bytes));
        if (handle != 0) {
            if (out_handle != nullptr) {
                *out_handle = handle;
            }
            if (width_stride > 0 && height_stride > 0) {
                return wrapbuffer_handle(handle, width, height, format,
                                         width_stride, height_stride);
            }
            return wrapbuffer_handle(handle, width, height, format);
        }
    }

    // 如果 import 失败，则退回到直接 wrap fd 的兼容路径。
    // 这样做是为了在不同 RGA 库版本和板端环境下尽量提高兼容性。
    if (width_stride > 0 && height_stride > 0) {
        return wrapbuffer_fd(fd, width, height, format, width_stride, height_stride);
    }
    return wrapbuffer_fd(fd, width, height, format);
}

// 主显示路径：把 NV12/NV21 相机帧转成 BGRX8888 显示缓冲区。
int RgaFilter::prepare_for_display(int src_fd, std::size_t src_size_bytes,
                                   int src_width, int src_height,
                                   int src_stride_pixels,
                                   int dst_fd, std::size_t dst_size_bytes,
                                   int dst_width, int dst_height,
                                   int dst_stride_pixels) {
    // 分别记录源缓冲区和目标缓冲区可能生成的 RGA handle。
    // 后面会交给 ImportedBufferHandle 守卫对象自动托管。
    rga_buffer_handle_t source_handle = 0;
    rga_buffer_handle_t destination_handle = 0;

    // 把“相机 dma-buf”和“显示 dma-buf”都包装成 RGA 认识的 buffer 描述。
    const rga_buffer_t source_buffer = wrap_fd_buffer(
        src_fd, src_size_bytes, src_width, src_height, source_format_,
        src_stride_pixels, src_height, &source_handle);
    const rga_buffer_t destination_buffer = wrap_fd_buffer(
        dst_fd, dst_size_bytes, dst_width, dst_height, RK_FORMAT_BGRX_8888,
        dst_stride_pixels, dst_height, &destination_handle);

    // 从这里开始，无论函数后面成功还是失败，handle 都会在作用域结束时自动释放。
    ImportedBufferHandle source_guard(source_handle);
    ImportedBufferHandle destination_guard(destination_handle);

    // 执行真正的颜色空间转换：
    // - 输入：NV12 / NV21
    // - 输出：BGRX8888
    //
    // 这里沿用当前工程已经在板端验证通过的 BT601_FULL 参数。
    const int result = imcvtcolor(source_buffer, destination_buffer,
                                  source_format_, RK_FORMAT_BGRX_8888,
                                  IM_YUV_TO_RGB_BT601_FULL);
    if (result < 0) {
        std::cerr << "RGA imcvtcolor to display buffer failed: " << result
                  << " src_size_bytes=" << src_size_bytes
                  << " dst_size_bytes=" << dst_size_bytes
                  << " src_stride_pixels=" << src_stride_pixels
                  << " dst_stride_pixels=" << dst_stride_pixels
                  << " src_format=" << source_format_name() << std::endl;
    }

    return result;
}

// 视频推理路径：做颜色转换、letterbox 和旋转，产出模型输入缓冲区。
int RgaFilter::prepare_for_inference(int src_fd, std::size_t src_size_bytes,
                                     int src_width, int src_height,
                                     int src_stride_pixels,
                                     int dst_fd, std::size_t dst_size_bytes,
                                     int dst_width, int dst_height,
                                     int dst_stride_bytes,
                                     bool output_bgr) {
    const int inference_format = output_bgr ? RK_FORMAT_BGR_888 : RK_FORMAT_RGB_888;
    const int bpp = bytes_per_pixel_for_format(inference_format);
    if (bpp != 3) {
        return IM_STATUS_ILLEGAL_PARAM;
    }

    const float scale_x = static_cast<float>(dst_width) / static_cast<float>(src_width);
    const float scale_y = static_cast<float>(dst_height) / static_cast<float>(src_height);
    const float scale = std::min(scale_x, scale_y);
    const int resized_width = std::max(1, static_cast<int>(std::round(src_width * scale)));
    const int resized_height = std::max(1, static_cast<int>(std::round(src_height * scale)));
    const int left = (dst_width - resized_width) / 2;
    const int top = (dst_height - resized_height) / 2;

    if (!ensure_scratch_buffer(inference_color_buffer_, src_width, src_height, bpp)) {
        std::cerr << "RGA inference scratch color buffer allocation failed" << std::endl;
        return IM_STATUS_FAILED;
    }

    rga_buffer_handle_t src_handle = 0;
    rga_buffer_handle_t color_handle = 0;
    rga_buffer_handle_t dst_handle = 0;

    const rga_buffer_t src_buffer = wrap_fd_buffer(
        src_fd, src_size_bytes, src_width, src_height, source_format_,
        src_stride_pixels, src_height, &src_handle);
    const rga_buffer_t color_buffer = wrap_fd_buffer(
        inference_color_buffer_.fd, inference_color_buffer_.size,
        inference_color_buffer_.width, inference_color_buffer_.height, inference_format,
        static_cast<int>(inference_color_buffer_.stride_bytes / bpp),
        inference_color_buffer_.height, &color_handle);
    const rga_buffer_t dst_buffer = wrap_fd_buffer(
        dst_fd, dst_size_bytes, dst_width, dst_height, inference_format,
        dst_stride_bytes / bpp, dst_height, &dst_handle);

    ImportedBufferHandle src_guard(src_handle);
    ImportedBufferHandle color_guard(color_handle);
    ImportedBufferHandle dst_guard(dst_handle);

    int result = imcvtcolor(src_buffer, color_buffer, source_format_, inference_format,
                            IM_YUV_TO_RGB_BT601_FULL);
    if (result < 0) {
        std::cerr << "RGA imcvtcolor for inference failed: " << result
                  << " src_format=" << source_format_name() << std::endl;
        return result;
    }

    result = imfill(dst_buffer, {0, 0, dst_width, dst_height}, 0x727272);
    if (result < 0) {
        std::cerr << "RGA imfill for inference failed: " << result << std::endl;
        return result;
    }

    im_rect src_rect = {0, 0, src_width, src_height};
    im_rect dst_rect = {left, top, resized_width, resized_height};
    im_rect pat_rect = {0, 0, 0, 0};
    rga_buffer_t pat_buffer = {};

    result = improcess(color_buffer, dst_buffer, pat_buffer,
                       src_rect, dst_rect, pat_rect, IM_HAL_TRANSFORM_ROT_180);
    if (result < 0) {
        std::cerr << "RGA improcess for inference failed: " << result
                  << " left=" << left
                  << " top=" << top
                  << " resized=" << resized_width << "x" << resized_height
                  << std::endl;
        return result;
    }

    return IM_STATUS_NOERROR;
}
