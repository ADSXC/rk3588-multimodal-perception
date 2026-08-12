#ifndef V4L2_CAPTURE_H
#define V4L2_CAPTURE_H

#include <linux/ioctl.h>
#include <linux/types.h>
#include <linux/videodev2.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

// 单个相机缓冲区的信息：
// - dbuf_fd 用于在 V4L2、RGA、显示链之间传递；
// - length 是缓冲区大小；
// - start 是用户态映射地址，主要供调试统计和 dump 使用。
struct BufferInfo {
    int dbuf_fd;
    std::size_t length;
    void* start;
};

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

// V4L2 采集封装：
// 负责格式协商、申请 DMA-HEAP 缓冲区、挂回 V4L2、取帧和回队。
class V4L2Capture {
public:
    explicit V4L2Capture(const std::string& dev_name);
    ~V4L2Capture();

    // 初始化采集节点并和驱动协商输出格式。
    [[nodiscard]] bool init(int width, int height, std::uint32_t pixel_format);
    [[nodiscard]] bool set_frame_rate(int fps);

    // 从 /dev/dma_heap/cma 申请若干块物理连续缓冲区。
    [[nodiscard]] bool alloc_buffers(int count);

    // 释放所有 mmap 和 dma-buf 句柄。
    void release_buffers();

    // 把申请到的 dma-buf 全部挂入 V4L2 队列。
    [[nodiscard]] bool prepare_v4l2_dmabuf();

    // 正式让驱动进入采集状态。
    [[nodiscard]] bool start_streaming();

    // 从驱动取回一帧，并返回对应的缓冲区索引。
    [[nodiscard]] bool get_frame(int& index);

    // 将处理完的缓冲区重新排回驱动队列。
    [[nodiscard]] bool back_frame(int index);

    int get_width() const { return width; }
    int get_height() const { return height; }
    std::uint32_t get_format() const { return format; }
    std::uint32_t get_stride() const { return bytes_per_line; }
    std::size_t get_sizeimage() const { return sizeimage; }

    // 当前为了兼容统计、RGA 和显示链调用，缓冲区数组暂时保持公开。
    std::vector<BufferInfo> buffers;
    std::size_t sizeimage = 0;

private:
    std::string device_name;
    int video_fd;
    int width;
    int height;
    std::uint32_t format;
    std::uint32_t bytes_per_line;
};

#endif
