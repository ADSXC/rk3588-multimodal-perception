#include <fcntl.h>
#include <linux/fb.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <cstdint>
#include <cstring>
#include <iostream>

int main() {
    const char* fb_path = "/dev/fb0";
    const int fb_fd = open(fb_path, O_RDWR);
    if (fb_fd < 0) {
        perror("open /dev/fb0");
        return 1;
    }

    fb_fix_screeninfo finfo;
    std::memset(&finfo, 0, sizeof(finfo));
    if (ioctl(fb_fd, FBIOGET_FSCREENINFO, &finfo) != 0) {
        perror("FBIOGET_FSCREENINFO");
        close(fb_fd);
        return 1;
    }

    fb_var_screeninfo vinfo;
    std::memset(&vinfo, 0, sizeof(vinfo));
    if (ioctl(fb_fd, FBIOGET_VSCREENINFO, &vinfo) != 0) {
        perror("FBIOGET_VSCREENINFO");
        close(fb_fd);
        return 1;
    }

    const size_t fb_size = static_cast<size_t>(finfo.line_length) * vinfo.yres_virtual;
    void* map = mmap(nullptr, fb_size, PROT_READ | PROT_WRITE, MAP_SHARED, fb_fd, 0);
    if (map == MAP_FAILED) {
        perror("mmap fb0");
        close(fb_fd);
        return 1;
    }

    std::cout << "fb0 info: "
              << vinfo.xres << "x" << vinfo.yres
              << " virtual=" << vinfo.xres_virtual << "x" << vinfo.yres_virtual
              << " bpp=" << vinfo.bits_per_pixel
              << " line_length=" << finfo.line_length << std::endl;

    if (vinfo.bits_per_pixel == 32) {
        auto* pixels = static_cast<uint32_t*>(map);
        const size_t stride_pixels = finfo.line_length / 4;
        for (uint32_t y = 0; y < vinfo.yres; ++y) {
            uint32_t* row = pixels + static_cast<size_t>(y) * stride_pixels;
            for (uint32_t x = 0; x < vinfo.xres; ++x) {
                row[x] = 0x00FFFFFFu;
            }
        }
    } else if (vinfo.bits_per_pixel == 16) {
        auto* pixels = static_cast<uint16_t*>(map);
        const size_t stride_pixels = finfo.line_length / 2;
        for (uint32_t y = 0; y < vinfo.yres; ++y) {
            uint16_t* row = pixels + static_cast<size_t>(y) * stride_pixels;
            for (uint32_t x = 0; x < vinfo.xres; ++x) {
                row[x] = 0xFFFFu;
            }
        }
    } else {
        std::cerr << "Unsupported fb0 bpp: " << vinfo.bits_per_pixel << std::endl;
        munmap(map, fb_size);
        close(fb_fd);
        return 1;
    }

    if (msync(map, fb_size, MS_SYNC) != 0) {
        perror("msync");
    }

    std::cout << "Filled /dev/fb0 with white." << std::endl;
    std::cout << "Press Enter to restore black and exit." << std::endl;
    std::cin.get();

    std::memset(map, 0, fb_size);
    msync(map, fb_size, MS_SYNC);

    munmap(map, fb_size);
    close(fb_fd);
    return 0;
}
