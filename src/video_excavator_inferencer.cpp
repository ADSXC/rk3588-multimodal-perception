#include "video_excavator_inferencer.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iostream>
#include <limits>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include <sys/stat.h>
#include <sys/mman.h>

#ifdef RK3588_HAVE_RKNN
#include <rknn_api.h>
#endif

namespace {

// letterbox 回缩放时需要记录的几何信息。
struct LetterboxMeta {
    float scale = 1.0f;
    int left = 0;
    int top = 0;
};

// 把不同输出 shape 统一映射成二维矩阵视图。
struct MatrixView {
    const float* data = nullptr;
    int rows = 0;
    int cols = 0;
    int original_rows = 0;
    int original_cols = 0;
    bool transposed = false;
};

// 尚未映射回原图坐标的原始检测框。
struct RawDetection {
    float x1 = 0.0f;
    float y1 = 0.0f;
    float x2 = 0.0f;
    float y2 = 0.0f;
    float score = 0.0f;
    int class_id = -1;
};

// 用于打印原始输出分数分布的轻量统计。
struct RawScoreStats {
    int candidate_count = 0;
    float max_score = 0.0f;
    int top_class = -1;
};

// 通用浮点钳位。
float clamp_float(float value, float low, float high) {
    return std::max(low, std::min(high, value));
}

// 计算两个框的 IoU，供 NMS 使用。
float box_iou(const RawDetection& a, const RawDetection& b) {
    const float x1 = std::max(a.x1, b.x1);
    const float y1 = std::max(a.y1, b.y1);
    const float x2 = std::min(a.x2, b.x2);
    const float y2 = std::min(a.y2, b.y2);
    const float inter_w = std::max(0.0f, x2 - x1);
    const float inter_h = std::max(0.0f, y2 - y1);
    const float inter = inter_w * inter_h;
    const float area_a = std::max(0.0f, a.x2 - a.x1) * std::max(0.0f, a.y2 - a.y1);
    const float area_b = std::max(0.0f, b.x2 - b.x1) * std::max(0.0f, b.y2 - b.y1);
    return inter / (area_a + area_b - inter + 1e-6f);
}

// 朴素 NMS：按分数排序后依次抑制重叠框。
std::vector<RawDetection> run_nms(std::vector<RawDetection> detections, float iou_threshold) {
    std::sort(detections.begin(), detections.end(),
              [](const RawDetection& a, const RawDetection& b) {
                  return a.score > b.score;
              });

    std::vector<RawDetection> kept;
    for (const RawDetection& candidate : detections) {
        bool suppressed = false;
        for (const RawDetection& accepted : kept) {
            if (box_iou(candidate, accepted) >= iou_threshold) {
                suppressed = true;
                break;
            }
        }
        if (!suppressed) {
            kept.push_back(candidate);
        }
    }
    return kept;
}

// 将 RKNN 输出张量解释成二维矩阵，兼容常见 YOLO 输出布局。
MatrixView make_matrix_view(const float* data,
                            const std::vector<int>& dims,
                            std::size_t element_count) {
    MatrixView view;
    view.data = data;

    std::vector<int> squeezed;
    for (int dim : dims) {
        if (dim > 1) {
            squeezed.push_back(dim);
        }
    }
    if (squeezed.empty()) {
        squeezed.push_back(static_cast<int>(element_count));
    }
    if (squeezed.size() != 2) {
        return view;
    }

    view.original_rows = squeezed[0];
    view.original_cols = squeezed[1];
    view.rows = squeezed[0];
    view.cols = squeezed[1];
    if (view.rows <= 85 && view.rows < view.cols) {
        view.transposed = true;
        view.rows = squeezed[1];
        view.cols = squeezed[0];
    }
    if (view.cols < 5) {
        view.rows = 0;
        view.cols = 0;
    }
    return view;
}

// 读取矩阵中某个元素，兼容转置和非转置两种布局。
float matrix_value(const MatrixView& view, int row, int col) {
    if (!view.transposed) {
        return view.data[row * view.original_cols + col];
    }
    return view.data[col * view.original_cols + row];
}

// 将单个输出张量解析成候选框。
std::vector<RawDetection> parse_single_output(const float* data,
                                              const std::vector<int>& dims,
                                              std::size_t element_count,
                                              float conf_threshold) {
    const MatrixView matrix = make_matrix_view(data, dims, element_count);
    std::vector<RawDetection> detections;
    if (matrix.rows <= 0 || matrix.cols <= 0) {
        return detections;
    }

    for (int row = 0; row < matrix.rows; ++row) {
        RawDetection detection;
        if (matrix.cols == 5) {
            const float x = matrix_value(matrix, row, 0);
            const float y = matrix_value(matrix, row, 1);
            const float w = matrix_value(matrix, row, 2);
            const float h = matrix_value(matrix, row, 3);
            const float score = matrix_value(matrix, row, 4);
            if (score < conf_threshold) {
                continue;
            }
            detection.x1 = x - w * 0.5f;
            detection.y1 = y - h * 0.5f;
            detection.x2 = x + w * 0.5f;
            detection.y2 = y + h * 0.5f;
            detection.score = score;
            detection.class_id = 0;
            detections.push_back(detection);
            continue;
        }

        if (matrix.cols == 6) {
            const float score = matrix_value(matrix, row, 4);
            if (score < conf_threshold) {
                continue;
            }
            detection.x1 = matrix_value(matrix, row, 0);
            detection.y1 = matrix_value(matrix, row, 1);
            detection.x2 = matrix_value(matrix, row, 2);
            detection.y2 = matrix_value(matrix, row, 3);
            detection.score = score;
            detection.class_id = static_cast<int>(std::round(matrix_value(matrix, row, 5)));
            detections.push_back(detection);
            continue;
        }

        const float x = matrix_value(matrix, row, 0);
        const float y = matrix_value(matrix, row, 1);
        const float w = matrix_value(matrix, row, 2);
        const float h = matrix_value(matrix, row, 3);
        const float objectness = matrix_value(matrix, row, 4);

        int best_class = 0;
        float best_class_score = -1.0f;
        for (int col = 5; col < matrix.cols; ++col) {
            const float class_score = matrix_value(matrix, row, col);
            if (class_score > best_class_score) {
                best_class_score = class_score;
                best_class = col - 5;
            }
        }

        const float score = objectness * best_class_score;
        if (score < conf_threshold) {
            continue;
        }
        detection.x1 = x - w * 0.5f;
        detection.y1 = y - h * 0.5f;
        detection.x2 = x + w * 0.5f;
        detection.y2 = y + h * 0.5f;
        detection.score = score;
        detection.class_id = best_class;
        detections.push_back(detection);
    }

    return detections;
}

// 从原始输出里抽取“最大分数/类别”等调试统计信息。
RawScoreStats raw_score_stats_from_output(const float* data,
                                          const std::vector<int>& dims,
                                          std::size_t element_count) {
    RawScoreStats stats;
    const MatrixView matrix = make_matrix_view(data, dims, element_count);
    if (matrix.rows <= 0 || matrix.cols <= 0) {
        return stats;
    }

    stats.candidate_count = matrix.rows;
    for (int row = 0; row < matrix.rows; ++row) {
        float score = 0.0f;
        int class_id = -1;
        if (matrix.cols == 5) {
            score = matrix_value(matrix, row, 4);
            class_id = 0;
        } else if (matrix.cols == 6) {
            score = matrix_value(matrix, row, 4);
            class_id = static_cast<int>(std::round(matrix_value(matrix, row, 5)));
        } else {
            const float objectness = matrix_value(matrix, row, 4);
            float best_class_score = -1.0f;
            int best_class = 0;
            for (int col = 5; col < matrix.cols; ++col) {
                const float class_score = matrix_value(matrix, row, col);
                if (class_score > best_class_score) {
                    best_class_score = class_score;
                    best_class = col - 5;
                }
            }
            score = objectness * best_class_score;
            class_id = best_class;
        }

        if (score > stats.max_score) {
            stats.max_score = score;
            stats.top_class = class_id;
        }
    }
    return stats;
}

// 将 letterbox 坐标系下的检测框映射回原始图像尺寸。
std::vector<RawDetection> scale_back(std::vector<RawDetection> detections,
                                     const LetterboxMeta& meta,
                                     int original_width,
                                     int original_height) {
    for (RawDetection& detection : detections) {
        detection.x1 = clamp_float((detection.x1 - meta.left) / meta.scale, 0.0f,
                                   static_cast<float>(original_width));
        detection.y1 = clamp_float((detection.y1 - meta.top) / meta.scale, 0.0f,
                                   static_cast<float>(original_height));
        detection.x2 = clamp_float((detection.x2 - meta.left) / meta.scale, 0.0f,
                                   static_cast<float>(original_width));
        detection.y2 = clamp_float((detection.y2 - meta.top) / meta.scale, 0.0f,
                                   static_cast<float>(original_height));
    }
    return detections;
}

// 把整个模型文件读入内存，供 rknn_init 使用。
bool load_file_to_memory(const std::string& path, std::vector<unsigned char>& bytes) {
    std::ifstream input(path.c_str(), std::ios::binary);
    if (!input.good()) {
        return false;
    }
    input.seekg(0, std::ios::end);
    const std::streamoff size = input.tellg();
    if (size <= 0) {
        return false;
    }
    bytes.resize(static_cast<std::size_t>(size));
    input.seekg(0, std::ios::beg);
    input.read(reinterpret_cast<char*>(bytes.data()), size);
    return input.good();
}

// 调试 dump 目录不存在时自动创建。
bool ensure_directory(const std::string& path) {
    struct stat st = {};
    if (stat(path.c_str(), &st) == 0) {
        return S_ISDIR(st.st_mode);
    }
    return mkdir(path.c_str(), 0777) == 0;
}

// 把输入张量导出成 PPM，便于检查颜色顺序和 letterbox 是否正确。
bool write_ppm_rgb(const std::string& path,
                   const unsigned char* data,
                   int width,
                   int height,
                   bool data_is_bgr) {
    std::ofstream output(path.c_str(), std::ios::binary);
    if (!output.good()) {
        return false;
    }
    output << "P6\n" << width << " " << height << "\n255\n";
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            const std::size_t base =
                (static_cast<std::size_t>(y) * static_cast<std::size_t>(width) + x) * 3;
            const unsigned char c0 = data[base + 0];
            const unsigned char c1 = data[base + 1];
            const unsigned char c2 = data[base + 2];
            const unsigned char rgb[3] = {
                data_is_bgr ? c2 : c0,
                c1,
                data_is_bgr ? c0 : c2,
            };
            output.write(reinterpret_cast<const char*>(rgb), 3);
        }
    }
    return output.good();
}

}  // namespace

// RKNN 推理器内部状态，包括模型、上下文、输入输出描述和调试配置。
struct VideoExcavatorInferencer::Impl {
    VideoDetectionConfig config;
    std::string error_message;
    std::vector<unsigned char> input_tensor;
    std::string debug_dump_dir = "/tmp/cpp_excavator_inputs";
    int debug_dump_keep_count = 12;

#ifdef RK3588_HAVE_RKNN
    rknn_context context = 0;
    bool ready = false;
    int input_count = 0;
    int output_count = 0;
    rknn_tensor_attr input_attr = {};
    std::vector<rknn_tensor_attr> output_attrs;
    std::vector<unsigned char> model_bytes;
#else
    bool ready = false;
#endif

    bool initialize(const VideoDetectionConfig& new_config);
    VideoEventResult infer_from_bgrx_fd(int fd, std::size_t size_bytes,
                                        int width, int height,
                                        int stride_bytes,
                                        std::uint64_t frame_number);
    VideoEventResult infer_from_preprocessed_fd(int fd, std::size_t size_bytes,
                                                int width, int height,
                                                int stride_bytes,
                                                int original_width,
                                                int original_height,
                                                std::uint64_t frame_number);
    void fill_letterboxed_input(const unsigned char* bgrx,
                                int width,
                                int height,
                                int stride_bytes,
                                LetterboxMeta& meta);
    void dump_input_tensor_if_needed(std::uint64_t frame_number);
    void dump_preprocessed_buffer_if_needed(const unsigned char* data,
                                            int width,
                                            int height,
                                            std::uint64_t frame_number);
};

VideoExcavatorInferencer::VideoExcavatorInferencer() : impl_(new Impl()) {}
VideoExcavatorInferencer::~VideoExcavatorInferencer() {
#ifdef RK3588_HAVE_RKNN
    if (impl_ && impl_->context != 0) {
        rknn_destroy(impl_->context);
        impl_->context = 0;
    }
#endif
}

bool VideoExcavatorInferencer::initialize(const VideoDetectionConfig& config) {
    return impl_->initialize(config);
}

bool VideoExcavatorInferencer::is_ready() const {
    return impl_->ready;
}

const char* VideoExcavatorInferencer::last_error() const {
    return impl_->error_message.c_str();
}

VideoEventResult VideoExcavatorInferencer::infer_from_bgrx_fd(int fd, std::size_t size_bytes,
                                                              int width, int height,
                                                              int stride_bytes,
                                                              std::uint64_t frame_number) {
    return impl_->infer_from_bgrx_fd(fd, size_bytes, width, height, stride_bytes,
                                     frame_number);
}

VideoEventResult VideoExcavatorInferencer::infer_from_preprocessed_fd(
    int fd, std::size_t size_bytes, int width, int height, int stride_bytes,
    int original_width, int original_height, std::uint64_t frame_number) {
    return impl_->infer_from_preprocessed_fd(fd, size_bytes, width, height, stride_bytes,
                                             original_width, original_height, frame_number);
}

// 初始化 RKNN runtime、模型和输入输出属性。
bool VideoExcavatorInferencer::Impl::initialize(const VideoDetectionConfig& new_config) {
    config = new_config;
    error_message.clear();
    ready = false;

    if (config.model_path.empty()) {
        error_message = "model path is empty";
        return false;
    }

#ifndef RK3588_HAVE_RKNN
    error_message =
        "RKNN support is not compiled in. Missing rknn_api.h or librknnrt during build.";
    return false;
#else
    if (!load_file_to_memory(config.model_path, model_bytes)) {
        error_message = "failed to read model file: " + config.model_path;
        return false;
    }

    const int init_result = rknn_init(&context, model_bytes.data(), model_bytes.size(), 0, NULL);
    if (init_result != RKNN_SUCC) {
        error_message = "rknn_init failed: " + std::to_string(init_result);
        return false;
    }

    const int core_result = rknn_set_core_mask(context, RKNN_NPU_CORE_0_1_2);
    if (core_result != RKNN_SUCC) {
        error_message = "rknn_set_core_mask failed: " + std::to_string(core_result);
        rknn_destroy(context);
        context = 0;
        return false;
    }

    rknn_input_output_num io_num = {};
    if (rknn_query(context, RKNN_QUERY_IN_OUT_NUM, &io_num, sizeof(io_num)) != RKNN_SUCC) {
        error_message = "rknn_query(RKNN_QUERY_IN_OUT_NUM) failed";
        rknn_destroy(context);
        context = 0;
        return false;
    }

    input_count = io_num.n_input;
    output_count = io_num.n_output;
    std::memset(&input_attr, 0, sizeof(rknn_tensor_attr));
    input_attr.index = 0;
    if (rknn_query(context, RKNN_QUERY_INPUT_ATTR,
                   &input_attr, sizeof(rknn_tensor_attr)) != RKNN_SUCC) {
        error_message = "rknn_query(RKNN_QUERY_INPUT_ATTR) failed";
        rknn_destroy(context);
        context = 0;
        return false;
    }
    output_attrs.resize(output_count);
    for (int index = 0; index < output_count; ++index) {
        std::memset(&output_attrs[index], 0, sizeof(rknn_tensor_attr));
        output_attrs[index].index = index;
        if (rknn_query(context, RKNN_QUERY_OUTPUT_ATTR,
                       &output_attrs[index], sizeof(rknn_tensor_attr)) != RKNN_SUCC) {
            error_message = "rknn_query(RKNN_QUERY_OUTPUT_ATTR) failed";
            rknn_destroy(context);
            context = 0;
            return false;
        }
    }

    input_tensor.resize(static_cast<std::size_t>(config.input_size) *
                        static_cast<std::size_t>(config.input_size) * 3);
    ready = true;
    std::cout << "[video] RKNN initialized, model=" << config.model_path
              << " input_size=" << config.input_size
              << " conf=" << config.conf_threshold
              << " iou=" << config.iou_threshold
              << " cls=" << config.target_class
              << " color=" << (config.bgr_input ? "BGR" : "RGB")
              << std::endl;
    return true;
#endif
}

// 从显示用 BGRX 缓冲区构造 letterbox 后的模型输入张量。
void VideoExcavatorInferencer::Impl::fill_letterboxed_input(const unsigned char* bgrx,
                                                            int width,
                                                            int height,
                                                            int stride_bytes,
                                                            LetterboxMeta& meta) {
    std::fill(input_tensor.begin(), input_tensor.end(), static_cast<unsigned char>(114));

    const float scale_x = static_cast<float>(config.input_size) / static_cast<float>(width);
    const float scale_y = static_cast<float>(config.input_size) / static_cast<float>(height);
    meta.scale = std::min(scale_x, scale_y);
    const int resized_width = std::max(1, static_cast<int>(std::round(width * meta.scale)));
    const int resized_height = std::max(1, static_cast<int>(std::round(height * meta.scale)));
    meta.left = (config.input_size - resized_width) / 2;
    meta.top = (config.input_size - resized_height) / 2;

    for (int dst_y = 0; dst_y < resized_height; ++dst_y) {
        const int src_y_unrotated = std::min(height - 1,
                                             static_cast<int>(dst_y / meta.scale));
        const int src_y = height - 1 - src_y_unrotated;
        const unsigned char* src_row = bgrx + static_cast<std::size_t>(src_y) * stride_bytes;
        for (int dst_x = 0; dst_x < resized_width; ++dst_x) {
            const int src_x_unrotated = std::min(width - 1,
                                                 static_cast<int>(dst_x / meta.scale));
            const int src_x = width - 1 - src_x_unrotated;
            const unsigned char* src_px = src_row + static_cast<std::size_t>(src_x) * 4;
            const int out_x = meta.left + dst_x;
            const int out_y = meta.top + dst_y;
            const std::size_t base =
                (static_cast<std::size_t>(out_y) * config.input_size + out_x) * 3;

            const unsigned char b = src_px[0];
            const unsigned char g = src_px[1];
            const unsigned char r = src_px[2];
            if (config.bgr_input) {
                input_tensor[base + 0] = b;
                input_tensor[base + 1] = g;
                input_tensor[base + 2] = r;
            } else {
                input_tensor[base + 0] = r;
                input_tensor[base + 1] = g;
                input_tensor[base + 2] = b;
            }
        }
    }
}

// 定期 dump 当前输入张量，帮助排查颜色顺序和旋转问题。
void VideoExcavatorInferencer::Impl::dump_input_tensor_if_needed(std::uint64_t frame_number) {
    if (debug_dump_keep_count <= 0) {
        return;
    }
    if (!ensure_directory(debug_dump_dir)) {
        return;
    }

    const int interval = std::max(1, config.log_interval);
    const int slot = static_cast<int>(
        (frame_number / static_cast<std::uint64_t>(interval)) %
        static_cast<std::uint64_t>(debug_dump_keep_count));

    std::ostringstream path;
    path << debug_dump_dir << "/input_slot_";
    if (slot < 10) {
        path << '0';
    }
    path << slot << "_frame_" << frame_number << ".ppm";

    write_ppm_rgb(path.str(), input_tensor.data(), config.input_size, config.input_size,
                  config.bgr_input);
}

// 对已经由 RGA 预处理好的 RGB/BGR buffer 也提供同样的 dump 能力。
void VideoExcavatorInferencer::Impl::dump_preprocessed_buffer_if_needed(
    const unsigned char* data, int width, int height, std::uint64_t frame_number) {
    if (debug_dump_keep_count <= 0) {
        return;
    }
    if (!ensure_directory(debug_dump_dir)) {
        return;
    }

    const int interval = std::max(1, config.log_interval);
    const int slot = static_cast<int>(
        (frame_number / static_cast<std::uint64_t>(interval)) %
        static_cast<std::uint64_t>(debug_dump_keep_count));

    std::ostringstream path;
    path << debug_dump_dir << "/input_slot_";
    if (slot < 10) {
        path << '0';
    }
    path << slot << "_frame_" << frame_number << ".ppm";

    write_ppm_rgb(path.str(), data, width, height, config.bgr_input);
}

// 直接从显示链 BGRX 缓冲区推理，主要用于调试和验证路径。
VideoEventResult VideoExcavatorInferencer::Impl::infer_from_bgrx_fd(
    int fd, std::size_t size_bytes, int width, int height, int stride_bytes,
    std::uint64_t frame_number) {
    VideoEventResult result;
    result.frame_number = frame_number;
    if (!ready) {
        return result;
    }

#ifndef RK3588_HAVE_RKNN
    return result;
#else
    void* mapped = mmap(nullptr, size_bytes, PROT_READ, MAP_SHARED, fd, 0);
    if (mapped == MAP_FAILED) {
        error_message = "mmap display buffer failed";
        return result;
    }

    LetterboxMeta meta;
    fill_letterboxed_input(static_cast<const unsigned char*>(mapped), width, height,
                           stride_bytes, meta);
    munmap(mapped, size_bytes);

    rknn_input input = {};
    input.index = 0;
    input.type = RKNN_TENSOR_UINT8;
    input.size = input_tensor.size();
    input.fmt = RKNN_TENSOR_NHWC;
    input.buf = input_tensor.data();
    input.pass_through = 0;

    if (rknn_inputs_set(context, 1, &input) != RKNN_SUCC) {
        error_message = "rknn_inputs_set failed";
        return result;
    }
    if (rknn_run(context, nullptr) != RKNN_SUCC) {
        error_message = "rknn_run failed";
        return result;
    }

    std::vector<rknn_output> outputs(output_count);
    std::memset(outputs.data(), 0, outputs.size() * sizeof(rknn_output));
    for (int index = 0; index < output_count; ++index) {
        outputs[index].want_float = 1;
        outputs[index].index = index;
    }
    if (rknn_outputs_get(context, output_count, outputs.data(), nullptr) != RKNN_SUCC) {
        error_message = "rknn_outputs_get failed";
        return result;
    }

    std::vector<RawDetection> best_detections;
    std::pair<int, float> best_metric(-1, -1.0f);
    RawScoreStats best_raw_stats;
    std::vector<int> best_dims;
    for (int index = 0; index < output_count; ++index) {
        if (outputs[index].buf == nullptr) {
            continue;
        }
        std::vector<int> dims;
        for (unsigned int d = 0; d < output_attrs[index].n_dims; ++d) {
            dims.push_back(static_cast<int>(output_attrs[index].dims[d]));
        }
        const RawScoreStats raw_stats = raw_score_stats_from_output(
            static_cast<const float*>(outputs[index].buf),
            dims, output_attrs[index].n_elems);
        std::vector<RawDetection> detections = parse_single_output(
            static_cast<const float*>(outputs[index].buf),
            dims, output_attrs[index].n_elems,
            config.conf_threshold);
        detections = run_nms(detections, config.iou_threshold);

        float max_score = 0.0f;
        for (const RawDetection& detection : detections) {
            max_score = std::max(max_score, detection.score);
        }
        const std::pair<int, float> metric(
            static_cast<int>(detections.size()), max_score);
        if (metric > best_metric) {
            best_metric = metric;
            best_raw_stats = raw_stats;
            best_dims = dims;
            best_detections.swap(detections);
        }
    }

    rknn_outputs_release(context, output_count, outputs.data());

    best_detections = scale_back(best_detections, meta, width, height);

    result.valid = true;
    for (const RawDetection& detection : best_detections) {
        if (detection.class_id != config.target_class) {
            continue;
        }
        if (detection.score < config.conf_threshold) {
            continue;
        }
        VideoDetection final_detection;
        final_detection.x1 = detection.x1;
        final_detection.y1 = detection.y1;
        final_detection.x2 = detection.x2;
        final_detection.y2 = detection.y2;
        final_detection.score = detection.score;
        final_detection.class_id = detection.class_id;
        result.detections.push_back(final_detection);
    }
    result.has_excavator = !result.detections.empty();
    const int interval = std::max(1, config.log_interval);
    if ((frame_number % static_cast<std::uint64_t>(interval)) == 0) {
        dump_input_tensor_if_needed(frame_number);
        std::cout << "[video][raw] frame=" << frame_number
                  << " cand=" << best_raw_stats.candidate_count
                  << " max_score=" << best_raw_stats.max_score
                  << " top_cls=" << best_raw_stats.top_class
                  << " color=" << (config.bgr_input ? "BGR" : "RGB")
                  << " layout=NHWC"
                  << std::endl;
        if (!best_dims.empty()) {
            std::cout << "[video][shape] frame=" << frame_number << " dims=";
            for (std::size_t i = 0; i < best_dims.size(); ++i) {
                std::cout << (i == 0 ? "" : "x") << best_dims[i];
            }
            std::cout << std::endl;
        }
        if (result.has_excavator) {
            float max_conf = 0.0f;
            for (const VideoDetection& detection : result.detections) {
                max_conf = std::max(max_conf, detection.score);
            }
            std::cout << "[video][hit] frame=" << frame_number
                      << " count=" << result.detections.size()
                      << " max_conf=" << max_conf
                      << std::endl;
        }
    }
    return result;
#endif
}

// 从 RGA 预处理完成的模型输入缓冲区推理，是统一主程序的主路径。
VideoEventResult VideoExcavatorInferencer::Impl::infer_from_preprocessed_fd(
    int fd, std::size_t size_bytes, int width, int height, int stride_bytes,
    int original_width, int original_height, std::uint64_t frame_number) {
    VideoEventResult result;
    result.frame_number = frame_number;
    if (!ready) {
        return result;
    }

#ifndef RK3588_HAVE_RKNN
    return result;
#else
    void* mapped = mmap(nullptr, size_bytes, PROT_READ, MAP_SHARED, fd, 0);
    if (mapped == MAP_FAILED) {
        error_message = "mmap preprocessed buffer failed";
        return result;
    }

    const auto* input_data = static_cast<const unsigned char*>(mapped);
    rknn_tensor_mem* input_mem =
        rknn_create_mem_from_fd(context, fd, mapped, static_cast<uint32_t>(size_bytes), 0);
    if (input_mem == nullptr) {
        munmap(mapped, size_bytes);
        error_message = "rknn_create_mem_from_fd failed";
        return result;
    }

    rknn_tensor_attr io_attr = input_attr;
    io_attr.type = RKNN_TENSOR_UINT8;
    io_attr.fmt = RKNN_TENSOR_NHWC;
    io_attr.pass_through = 0;
    io_attr.h_stride = 0;

    const int set_mem_result = rknn_set_io_mem(context, input_mem, &io_attr);
    if (set_mem_result != RKNN_SUCC) {
        rknn_destroy_mem(context, input_mem);
        munmap(mapped, size_bytes);
        error_message = "rknn_set_io_mem failed: " + std::to_string(set_mem_result);
        return result;
    }
    if (rknn_run(context, nullptr) != RKNN_SUCC) {
        rknn_destroy_mem(context, input_mem);
        munmap(mapped, size_bytes);
        error_message = "rknn_run failed";
        return result;
    }

    std::vector<rknn_output> outputs(output_count);
    std::memset(outputs.data(), 0, outputs.size() * sizeof(rknn_output));
    for (int index = 0; index < output_count; ++index) {
        outputs[index].want_float = 1;
        outputs[index].index = index;
    }
    if (rknn_outputs_get(context, output_count, outputs.data(), nullptr) != RKNN_SUCC) {
        rknn_destroy_mem(context, input_mem);
        munmap(mapped, size_bytes);
        error_message = "rknn_outputs_get failed";
        return result;
    }

    const float scale_x = static_cast<float>(config.input_size) /
                          static_cast<float>(original_width);
    const float scale_y = static_cast<float>(config.input_size) /
                          static_cast<float>(original_height);
    LetterboxMeta meta;
    meta.scale = std::min(scale_x, scale_y);
    const int resized_width =
        std::max(1, static_cast<int>(std::round(original_width * meta.scale)));
    const int resized_height =
        std::max(1, static_cast<int>(std::round(original_height * meta.scale)));
    meta.left = (config.input_size - resized_width) / 2;
    meta.top = (config.input_size - resized_height) / 2;

    std::vector<RawDetection> best_detections;
    std::pair<int, float> best_metric(-1, -1.0f);
    RawScoreStats best_raw_stats;
    std::vector<int> best_dims;
    for (int index = 0; index < output_count; ++index) {
        if (outputs[index].buf == nullptr) {
            continue;
        }
        std::vector<int> dims;
        for (unsigned int d = 0; d < output_attrs[index].n_dims; ++d) {
            dims.push_back(static_cast<int>(output_attrs[index].dims[d]));
        }
        const RawScoreStats raw_stats = raw_score_stats_from_output(
            static_cast<const float*>(outputs[index].buf),
            dims, output_attrs[index].n_elems);
        std::vector<RawDetection> detections = parse_single_output(
            static_cast<const float*>(outputs[index].buf),
            dims, output_attrs[index].n_elems,
            config.conf_threshold);
        detections = run_nms(detections, config.iou_threshold);

        float max_score = 0.0f;
        for (const RawDetection& detection : detections) {
            max_score = std::max(max_score, detection.score);
        }
        const std::pair<int, float> metric(
            static_cast<int>(detections.size()), max_score);
        if (metric > best_metric) {
            best_metric = metric;
            best_raw_stats = raw_stats;
            best_dims = dims;
            best_detections.swap(detections);
        }
    }

    rknn_outputs_release(context, output_count, outputs.data());
    rknn_destroy_mem(context, input_mem);
    best_detections = scale_back(best_detections, meta, original_width, original_height);

    result.valid = true;
    for (const RawDetection& detection : best_detections) {
        if (detection.class_id != config.target_class) {
            continue;
        }
        if (detection.score < config.conf_threshold) {
            continue;
        }
        VideoDetection final_detection;
        final_detection.x1 = detection.x1;
        final_detection.y1 = detection.y1;
        final_detection.x2 = detection.x2;
        final_detection.y2 = detection.y2;
        final_detection.score = detection.score;
        final_detection.class_id = detection.class_id;
        result.detections.push_back(final_detection);
    }
    result.has_excavator = !result.detections.empty();

    const int interval = std::max(1, config.log_interval);
    if ((frame_number % static_cast<std::uint64_t>(interval)) == 0) {
        dump_preprocessed_buffer_if_needed(input_data, width, height, frame_number);
        std::cout << "[video][raw] frame=" << frame_number
                  << " cand=" << best_raw_stats.candidate_count
                  << " max_score=" << best_raw_stats.max_score
                  << " top_cls=" << best_raw_stats.top_class
                  << " color=" << (config.bgr_input ? "BGR" : "RGB")
                  << " layout=NHWC"
                  << std::endl;
        if (!best_dims.empty()) {
            std::cout << "[video][shape] frame=" << frame_number << " dims=";
            for (std::size_t i = 0; i < best_dims.size(); ++i) {
                std::cout << (i == 0 ? "" : "x") << best_dims[i];
            }
            std::cout << std::endl;
        }
        if (result.has_excavator) {
            float max_conf = 0.0f;
            for (const VideoDetection& detection : result.detections) {
                max_conf = std::max(max_conf, detection.score);
            }
            std::cout << "[video][hit] frame=" << frame_number
                      << " count=" << result.detections.size()
                      << " max_conf=" << max_conf
                      << std::endl;
        }
    }

    munmap(mapped, size_bytes);
    return result;
#endif
}
