#ifndef RGA_FILTER_HPP
#define RGA_FILTER_HPP

#define IM2D_API 1

#include <cstddef>
#include <cstdint>

#include <rga/RgaApi.h>
#include <rga/im2d.h>
#include <rga/im2d_buffer.h>
#include <rga/im2d_type.h>

// RGA 处理封装：
// 负责把相机输出的 NV12/NV21 dma-buf 转成显示链和推理链需要的 RGB 格式。
class RgaFilter {
public:
    RgaFilter();
    ~RgaFilter();

    RgaFilter(const RgaFilter&) = delete;
    RgaFilter& operator=(const RgaFilter&) = delete;

    // 运行期切换输入源格式，便于调试或自动探测后覆盖默认值。
    void set_source_format(int format);

    [[nodiscard]] int source_format() const { return source_format_; }
    [[nodiscard]] const char* source_format_name() const;

    // 把相机源帧转换成显示链使用的 BGRX8888 缓冲区。
    [[nodiscard]] int prepare_for_display(int src_fd, std::size_t src_size_bytes,
                                          int src_width, int src_height,
                                          int src_stride_pixels,
                                          int dst_fd, std::size_t dst_size_bytes,
                                          int dst_width, int dst_height,
                                          int dst_stride_pixels);

    // 把相机源帧转换成视频模型输入缓冲区，并完成 letterbox/旋转所需预处理。
    [[nodiscard]] int prepare_for_inference(int src_fd, std::size_t src_size_bytes,
                                            int src_width, int src_height,
                                            int src_stride_pixels,
                                            int dst_fd, std::size_t dst_size_bytes,
                                            int dst_width, int dst_height,
                                            int dst_stride_bytes,
                                            bool output_bgr);

private:
    // 把一个 dma-buf fd 包装成 RGA 可识别的 rga_buffer_t。
    [[nodiscard]] static rga_buffer_t wrap_fd_buffer(
        int fd, std::size_t size_bytes, int width, int height, int format,
        int width_stride = 0, int height_stride = 0,
        rga_buffer_handle_t* out_handle = nullptr);

    // RGA 推理预处理链内部用到的临时缓冲区。
    struct ScratchBuffer {
        int fd = -1;
        std::size_t size = 0;
        std::uint32_t stride_bytes = 0;
        int width = 0;
        int height = 0;
    };

    // 确保临时缓冲区存在且尺寸满足当前处理需求。
    [[nodiscard]] bool ensure_scratch_buffer(ScratchBuffer& buffer,
                                             int width,
                                             int height,
                                             int bytes_per_pixel);
    void release_scratch_buffer(ScratchBuffer& buffer);

    // 当前输入源格式。
    int source_format_;

    // 推理链内部复用的中间缓冲区。
    ScratchBuffer inference_color_buffer_;
    ScratchBuffer inference_rotated_buffer_;
    ScratchBuffer inference_resized_buffer_;
};

#endif
