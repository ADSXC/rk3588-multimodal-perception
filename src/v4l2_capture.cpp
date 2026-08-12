#include "v4l2_capture.h"

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

// 仅记录设备名和基础状态，真正初始化在 init() 中完成。
V4L2Capture::V4L2Capture(const std::string& dev_name)
    : device_name(dev_name),
      video_fd(-1),
      width(0),
      height(0),
      format(0),
      bytes_per_line(0) {}

// 析构时只负责关闭视频节点；缓冲区释放统一由 release_buffers() 处理。
V4L2Capture::~V4L2Capture() {
    // 这里只负责关闭视频节点本身。
    // 缓冲区映射和 dma-buf fd 的释放统一交给 release_buffers()，这样资源职责更清楚。
    if (video_fd >= 0) {
        close(video_fd);
        std::cout << "[V4L2] closed " << device_name << std::endl;
    }
}

// 与驱动协商实际输出格式，并把真实结果回填到成员变量。
bool V4L2Capture::init(int width, int height, std::uint32_t pixel_format) {
    // init 的核心任务是“和驱动把格式协商清楚”。
    //
    // 调用方给进来的 width/height/pixfmt 只是“请求值”，
    // 真正最终生效的参数要以 VIDIOC_S_FMT 返回后的结果为准。
    this->width = width;
    this->height = height;
    this->format = pixel_format;

    video_fd = open(device_name.c_str(), O_RDWR | O_NONBLOCK, 0);
    if (video_fd < 0) {
        std::cerr << "open " << device_name << " failed: "
                  << strerror(errno) << std::endl;
        return false;
    }

    struct v4l2_format fmt;
    std::memset(&fmt, 0, sizeof(fmt));
    fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    fmt.fmt.pix_mp.width = width;
    fmt.fmt.pix_mp.height = height;
    fmt.fmt.pix_mp.pixelformat = format;
    fmt.fmt.pix_mp.field = V4L2_FIELD_ANY;

    if (ioctl(video_fd, VIDIOC_S_FMT, &fmt) < 0) {
        std::cerr << "VIDIOC_S_FMT failed: " << strerror(errno) << std::endl;
        return false;
    }

    // 这里必须回读驱动最终确认的参数。
    // 后续无论是申请缓冲区、统计 NV12，还是做 RGA 转换，都必须基于这里的真实值。
    sizeimage = fmt.fmt.pix_mp.plane_fmt[0].sizeimage;
    this->width = fmt.fmt.pix_mp.width;
    this->height = fmt.fmt.pix_mp.height;
    bytes_per_line = fmt.fmt.pix_mp.plane_fmt[0].bytesperline;

    std::cout << "[V4L2] format " << this->width << "x" << this->height
              << " sizeimage=" << sizeimage
              << " bytesperline=" << bytes_per_line << std::endl;
    return true;
}

bool V4L2Capture::set_frame_rate(int fps) {
    if (video_fd < 0) {
        std::cerr << "set_frame_rate called before init" << std::endl;
        return false;
    }
    if (fps <= 0) {
        std::cerr << "invalid fps: " << fps << std::endl;
        return false;
    }

    const __u32 try_types[] = {
        V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE,
        V4L2_BUF_TYPE_VIDEO_CAPTURE,
    };

    for (__u32 type : try_types) {
        struct v4l2_streamparm streamparm;
        std::memset(&streamparm, 0, sizeof(streamparm));
        streamparm.type = type;
        if (ioctl(video_fd, VIDIOC_G_PARM, &streamparm) < 0) {
            continue;
        }
        if (!(streamparm.parm.capture.capability & V4L2_CAP_TIMEPERFRAME)) {
            continue;
        }

        std::memset(&streamparm, 0, sizeof(streamparm));
        streamparm.type = type;
        streamparm.parm.capture.timeperframe.numerator = 1;
        streamparm.parm.capture.timeperframe.denominator = static_cast<unsigned int>(fps);
        if (ioctl(video_fd, VIDIOC_S_PARM, &streamparm) < 0) {
            continue;
        }

        struct v4l2_streamparm verify;
        std::memset(&verify, 0, sizeof(verify));
        verify.type = type;
        if (ioctl(video_fd, VIDIOC_G_PARM, &verify) < 0) {
            continue;
        }

        const unsigned int num = verify.parm.capture.timeperframe.numerator;
        const unsigned int den = verify.parm.capture.timeperframe.denominator;
        if (num == 0 || den == 0) {
            continue;
        }

        std::cout << "[V4L2] fps request=" << fps
                  << " applied=" << den << "/" << num
                  << " (" << (static_cast<double>(den) / static_cast<double>(num)) << " fps)"
                  << std::endl;
        return true;
    }

    std::cout << "[V4L2] frame-rate control unsupported on this node, continue with driver default fps"
              << std::endl;
    return true;
}

// 由用户态自己从 dma_heap/cma 申请缓冲区，后续再挂回 V4L2。
bool V4L2Capture::alloc_buffers(int count) {
    // 这一层不是让 V4L2 替我们分配内核缓冲区，而是我们自己从 dma_heap/cma 申请物理连续内存。
    //
    // 这样做的目的，是让同一块缓冲区后面既能给 V4L2 采集，也能给 RGA 和显示链继续复用，
    // 更符合当前工程追求的近零拷贝方向。
    const int heap_fd = open("/dev/dma_heap/cma", O_RDWR);
    if (heap_fd < 0) {
        perror("open /dev/dma_heap/cma");
        return false;
    }

    // 向页边界对齐，避免后续映射和底层设备使用时出现奇怪的长度问题。
    const std::size_t frame_size =
        (sizeimage + 4095) & ~static_cast<std::size_t>(4095);

    for (int i = 0; i < count; ++i) {
        struct dma_heap_allocation_data data;
        std::memset(&data, 0, sizeof(data));
        data.len = frame_size;
        data.fd_flags = O_CLOEXEC | O_RDWR;

        if (ioctl(heap_fd, DMA_HEAP_IOCTL_ALLOC, &data) < 0) {
            perror("DMA_HEAP_IOCTL_ALLOC");
            close(heap_fd);
            return false;
        }

        BufferInfo buffer;
        buffer.dbuf_fd = data.fd;
        buffer.length = frame_size;
        buffer.start = mmap(nullptr, buffer.length, PROT_READ | PROT_WRITE,
                            MAP_SHARED, buffer.dbuf_fd, 0);
        if (buffer.start == MAP_FAILED) {
            perror("mmap");
            close(buffer.dbuf_fd);
            close(heap_fd);
            return false;
        }

        buffers.push_back(buffer);
        std::cout << "[V4L2] allocated buffer " << i
                  << " fd=" << buffer.dbuf_fd << std::endl;
    }

    close(heap_fd);
    return true;
}

// 统一释放 mmap 和 dma-buf fd。
void V4L2Capture::release_buffers() {
    // 这里统一做两类释放：
    // 1. 解除用户态映射；
    // 2. 关闭 dma-buf fd。
    //
    // 顺序上先 munmap 再 close，更容易理解“先断开用户态访问，再释放底层 fd”。
    for (std::vector<BufferInfo>::iterator it = buffers.begin(); it != buffers.end(); ++it) {
        if (it->start != nullptr && it->start != MAP_FAILED) {
            munmap(it->start, it->length);
        }
        if (it->dbuf_fd >= 0) {
            close(it->dbuf_fd);
        }
    }
    buffers.clear();
}

// 告诉驱动当前采用 DMABUF 模式，并把外部分配好的缓冲区全部 QBUF。
bool V4L2Capture::prepare_v4l2_dmabuf() {
    // 这里的流程是：
    // 1. 通过 REQBUFS 告诉驱动我们要走 DMABUF 模式；
    // 2. 再把前面自己申请到的每块 dma-buf 逐个 QBUF 挂进去。
    //
    // 这样后面 DQBUF 取到的就不是驱动私有内存，而是我们自己这组可复用的缓冲区。
    struct v4l2_requestbuffers req;
    std::memset(&req, 0, sizeof(req));
    req.count = static_cast<unsigned int>(buffers.size());
    req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    req.memory = V4L2_MEMORY_DMABUF;

    if (ioctl(video_fd, VIDIOC_REQBUFS, &req) < 0) {
        perror("VIDIOC_REQBUFS");
        return false;
    }

    for (int i = 0; i < static_cast<int>(buffers.size()); ++i) {
        struct v4l2_buffer buf;
        struct v4l2_plane planes[1];
        std::memset(&buf, 0, sizeof(buf));
        std::memset(planes, 0, sizeof(planes));

        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        buf.memory = V4L2_MEMORY_DMABUF;
        buf.index = i;
        buf.length = 1;
        buf.m.planes = planes;
        buf.m.planes[0].m.fd = buffers[i].dbuf_fd;
        buf.m.planes[0].length = buffers[i].length;

        if (ioctl(video_fd, VIDIOC_QBUF, &buf) < 0) {
            perror("VIDIOC_QBUF");
            return false;
        }
    }

    std::cout << "[V4L2] attached " << buffers.size()
              << " dmabuf buffers" << std::endl;
    return true;
}

// 真正进入 stream on 状态。
bool V4L2Capture::start_streaming() {
    // 前面的准备都完成后，最后才真正 stream on。
    // 这是采集链进入“开始出帧”状态的那一步。
    enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    if (ioctl(video_fd, VIDIOC_STREAMON, &type) < 0) {
        perror("VIDIOC_STREAMON");
        return false;
    }

    std::cout << "[V4L2] stream on" << std::endl;
    return true;
}

// 先 poll 再 DQBUF，避免忙等并更好处理超时/中断。
bool V4L2Capture::get_frame(int& index) {
    // 这里先 poll，再 DQBUF。
    //
    // 原因是：
    // - poll 用来等待设备真正可读；
    // - DQBUF 才是把一帧从驱动队列里取出来。
    //
    // 这两步结合起来，比直接不断尝试 DQBUF 更稳，也更容易处理超时和中断。
    struct pollfd pfd;
    pfd.fd = video_fd;
    pfd.events = POLLIN;
    pfd.revents = 0;

    const int poll_ret = poll(&pfd, 1, 100);
    if (poll_ret < 0) {
        if (errno == EINTR) {
            return false;
        }
        perror("poll");
        return false;
    }
    if (poll_ret == 0) {
        return false;
    }

    struct v4l2_buffer buf;
    struct v4l2_plane planes[1];
    std::memset(&buf, 0, sizeof(buf));
    std::memset(planes, 0, sizeof(planes));

    buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    buf.memory = V4L2_MEMORY_DMABUF;
    buf.m.planes = planes;
    buf.length = 1;

    if (ioctl(video_fd, VIDIOC_DQBUF, &buf) < 0) {
        if (errno == EINTR || errno == EAGAIN) {
            return false;
        }
        perror("VIDIOC_DQBUF");
        return false;
    }

    index = buf.index;
    return true;
}

// 把处理完的缓冲区重新排回驱动队列。
bool V4L2Capture::back_frame(int index) {
    // back_frame 的意义是“把这一块缓冲区归还给驱动，允许它再次装下一帧新数据”。
    //
    // 这一步非常关键：如果某一帧处理完忘了回队，随着时间推移可用缓冲区会越来越少，
    // 最终整个采集链会因为没有空闲 buffer 而卡死。
    struct v4l2_buffer buf;
    struct v4l2_plane planes[1];
    std::memset(&buf, 0, sizeof(buf));
    std::memset(planes, 0, sizeof(planes));

    buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    buf.memory = V4L2_MEMORY_DMABUF;
    buf.index = index;
    buf.m.planes = planes;
    buf.length = 1;
    buf.m.planes[0].m.fd = buffers[index].dbuf_fd;
    buf.m.planes[0].length = buffers[index].length;

    if (ioctl(video_fd, VIDIOC_QBUF, &buf) < 0) {
        perror("VIDIOC_QBUF return");
        return false;
    }

    return true;
}
