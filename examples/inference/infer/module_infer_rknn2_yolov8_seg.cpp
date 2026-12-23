#include "module_infer_rknn2_yolov8_seg.hpp"

#include "utils/float16.hpp"
#include "utils/utils.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <numeric>
#include <vector>

namespace FFMedia
{
namespace
{

    constexpr int kBranchCount = 3;
    constexpr int kOutputsPerBranch = 4;
    constexpr int kMaskChannels = 32;
    constexpr size_t kMaxDetections = 128;

    struct Candidate {
        float x = 0.0f;
        float y = 0.0f;
        float width = 0.0f;
        float height = 0.0f;
        float score = 0.0f;
        int class_id = -1;
        std::array<float, kMaskChannels> mask_coeff{};
    };

    struct TensorReader {
        const FFTensor& tensor;

        float at(size_t index) const
        {
            switch (tensor.type) {
                case FFTensorDataType::INT8:
                    return (static_cast<float>(static_cast<const int8_t*>(tensor.data)[index])
                            - static_cast<float>(tensor.qnt_info.zero_point))
                           * tensor.qnt_info.scale;
                case FFTensorDataType::UINT8:
                    return (static_cast<float>(static_cast<const uint8_t*>(tensor.data)[index])
                            - static_cast<float>(tensor.qnt_info.zero_point))
                           * tensor.qnt_info.scale;
                case FFTensorDataType::INT16:
                    return (static_cast<float>(static_cast<const int16_t*>(tensor.data)[index])
                            - static_cast<float>(tensor.qnt_info.zero_point))
                           * tensor.qnt_info.scale;
                case FFTensorDataType::UINT16:
                    return (static_cast<float>(static_cast<const uint16_t*>(tensor.data)[index])
                            - static_cast<float>(tensor.qnt_info.zero_point))
                           * tensor.qnt_info.scale;
                case FFTensorDataType::INT32:
                    return (static_cast<float>(static_cast<const int32_t*>(tensor.data)[index])
                            - static_cast<float>(tensor.qnt_info.zero_point))
                           * tensor.qnt_info.scale;
                case FFTensorDataType::UINT32:
                    return (static_cast<float>(static_cast<const uint32_t*>(tensor.data)[index])
                            - static_cast<float>(tensor.qnt_info.zero_point))
                           * tensor.qnt_info.scale;
                case FFTensorDataType::FLOAT16:
                    return static_cast<float>(static_cast<const rknpu2::float16*>(tensor.data)[index]);
                case FFTensorDataType::FLOAT32:
                    return static_cast<const float*>(tensor.data)[index];
                default:
                    return 0.0f;
            }
        }
    };

    size_t tensorElementBytes(FFTensorDataType type)
    {
        switch (type) {
            case FFTensorDataType::INT8:
            case FFTensorDataType::UINT8:
            case FFTensorDataType::BOOL:
                return 1;
            case FFTensorDataType::FLOAT16:
            case FFTensorDataType::INT16:
            case FFTensorDataType::UINT16:
                return 2;
            case FFTensorDataType::FLOAT32:
            case FFTensorDataType::INT32:
            case FFTensorDataType::UINT32:
                return 4;
            case FFTensorDataType::INT64:
            case FFTensorDataType::UINT64:
                return 8;
            default:
                return 0;
        }
    }

    bool validTensor(const FFTensor& tensor, int channels, int height, int width)
    {
        if (tensor.data == nullptr || tensor.shape.size() != 4
            || tensor.shape[0] != 1 || tensor.shape[1] != channels
            || tensor.shape[2] != height || tensor.shape[3] != width)
            return false;

        const size_t element_bytes = tensorElementBytes(tensor.type);
        if (element_bytes == 0)
            return false;

        const size_t elements = static_cast<size_t>(channels)
                                * static_cast<size_t>(height)
                                * static_cast<size_t>(width);
        return tensor.size >= elements * element_bytes;
    }

    float overlap(const Candidate& a, const Candidate& b)
    {
        const float ax2 = a.x + a.width;
        const float ay2 = a.y + a.height;
        const float bx2 = b.x + b.width;
        const float by2 = b.y + b.height;
        const float iw = std::max(0.0f, std::min(ax2, bx2) - std::max(a.x, b.x) + 1.0f);
        const float ih = std::max(0.0f, std::min(ay2, by2) - std::max(a.y, b.y) + 1.0f);
        const float intersection = iw * ih;
        const float union_area = (a.width + 1.0f) * (a.height + 1.0f)
                                 + (b.width + 1.0f) * (b.height + 1.0f)
                                 - intersection;
        return union_area > 0.0f ? intersection / union_area : 0.0f;
    }

    bool tensorIsQuantized(FFTensorDataType type)
    {
        switch (type) {
            case FFTensorDataType::INT8:
            case FFTensorDataType::UINT8:
            case FFTensorDataType::INT16:
            case FFTensorDataType::UINT16:
            case FFTensorDataType::INT32:
            case FFTensorDataType::UINT32:
                return true;
            default:
                return false;
        }
    }

    // Largest strided class score in the raw integer domain. Values equal to
    // the bound are accepted (ties at exactly the threshold), matching the
    // score-sum filter semantics.
    template <typename T>
    int bestClassRaw(const T* base, size_t cell, int classes, int grid_size,
                     int64_t bound, int64_t& best_raw)
    {
        best_raw = bound - 1;
        int best_class = -1;
        for (int cls = 0; cls < classes; ++cls) {
            const int64_t value = static_cast<int64_t>(
                base[static_cast<size_t>(cls) * static_cast<size_t>(grid_size) + cell]);
            if (value > best_raw) {
                best_raw = value;
                best_class = cls;
            }
        }
        return best_class;
    }

    // Quantized-domain threshold, mirroring rknn_model_zoo's process_i8(): the
    // confidence threshold is mapped once into each output tensor's raw integer
    // domain, so grid cells are rejected with plain integer compares and never
    // pay for a dequantization.
    struct RawThreshold {
        const FFTensor& tensor;
        bool active = false;
        int64_t bound = 0;  // smallest raw value that passes (>= threshold)
        float f32_threshold;

        explicit RawThreshold(const FFTensor& t, float threshold)
            : tensor(t), f32_threshold(threshold)
        {
            if (tensorIsQuantized(t.type) && t.qnt_info.scale > 0.0f) {
                // (raw - zp) * scale >= threshold  <=>  raw >= ceil(th/s + zp)
                const double raw_bound = std::ceil(static_cast<double>(threshold)
                                                       / t.qnt_info.scale
                                                   + static_cast<double>(t.qnt_info.zero_point));
                bound = static_cast<int64_t>(raw_bound);
                active = true;
            }
        }

        bool below(size_t index) const
        {
            switch (tensor.type) {
                case FFTensorDataType::INT8:
                    return static_cast<const int8_t*>(tensor.data)[index] < bound;
                case FFTensorDataType::UINT8:
                    return static_cast<const uint8_t*>(tensor.data)[index] < bound;
                case FFTensorDataType::INT16:
                    return static_cast<const int16_t*>(tensor.data)[index] < bound;
                case FFTensorDataType::UINT16:
                    return static_cast<const uint16_t*>(tensor.data)[index] < bound;
                case FFTensorDataType::INT32:
                    return static_cast<const int32_t*>(tensor.data)[index] < bound;
                case FFTensorDataType::UINT32:
                    return static_cast<const uint32_t*>(tensor.data)[index] < bound;
                default:
                    return TensorReader{tensor}.at(index) < f32_threshold;
            }
        }

        // Largest strided class score in the raw integer domain; only the single
        // winner is dequantized by the caller.
        int bestClass(size_t cell, int classes, int grid_size, int64_t& best_raw) const
        {
            switch (tensor.type) {
                case FFTensorDataType::INT8:
                    return bestClassRaw(static_cast<const int8_t*>(tensor.data), cell,
                                        classes, grid_size, bound, best_raw);
                case FFTensorDataType::UINT8:
                    return bestClassRaw(static_cast<const uint8_t*>(tensor.data), cell,
                                        classes, grid_size, bound, best_raw);
                case FFTensorDataType::INT16:
                    return bestClassRaw(static_cast<const int16_t*>(tensor.data), cell,
                                        classes, grid_size, bound, best_raw);
                case FFTensorDataType::UINT16:
                    return bestClassRaw(static_cast<const uint16_t*>(tensor.data), cell,
                                        classes, grid_size, bound, best_raw);
                case FFTensorDataType::INT32:
                    return bestClassRaw(static_cast<const int32_t*>(tensor.data), cell,
                                        classes, grid_size, bound, best_raw);
                case FFTensorDataType::UINT32:
                    return bestClassRaw(static_cast<const uint32_t*>(tensor.data), cell,
                                        classes, grid_size, bound, best_raw);
                default:
                    return -1;  // never reached: inactive filters use the float path
            }
        }

        float dequantize(int64_t raw) const
        {
            return (static_cast<float>(raw) - static_cast<float>(tensor.qnt_info.zero_point))
                   * tensor.qnt_info.scale;
        }
    };

    // Type-specialized bulk dequantization: the type dispatch is hoisted out of
    // the loop so each type compiles into a tight auto-vectorizable pass. This
    // matters for the [1,32,160,160] prototype tensor (819K elements per frame),
    // where a per-element switch would dominate the whole postprocess.
    template <typename T>
    inline void dequantSpan(const void* data, size_t count, int32_t zp, float scale,
                            float* dst)
    {
        const T* src = static_cast<const T*>(data);
        const float zp_f = static_cast<float>(zp);
        for (size_t i = 0; i < count; ++i)
            dst[i] = (static_cast<float>(src[i]) - zp_f) * scale;
    }

    inline bool dequantRange(const FFTensor& tensor, float* dst, size_t count)
    {
        switch (tensor.type) {
            case FFTensorDataType::INT8:
                dequantSpan<int8_t>(tensor.data, count, tensor.qnt_info.zero_point,
                                    tensor.qnt_info.scale, dst);
                return true;
            case FFTensorDataType::UINT8:
                dequantSpan<uint8_t>(tensor.data, count, tensor.qnt_info.zero_point,
                                     tensor.qnt_info.scale, dst);
                return true;
            case FFTensorDataType::INT16:
                dequantSpan<int16_t>(tensor.data, count, tensor.qnt_info.zero_point,
                                     tensor.qnt_info.scale, dst);
                return true;
            case FFTensorDataType::UINT16:
                dequantSpan<uint16_t>(tensor.data, count, tensor.qnt_info.zero_point,
                                      tensor.qnt_info.scale, dst);
                return true;
            case FFTensorDataType::INT32:
                dequantSpan<int32_t>(tensor.data, count, tensor.qnt_info.zero_point,
                                     tensor.qnt_info.scale, dst);
                return true;
            case FFTensorDataType::UINT32:
                dequantSpan<uint32_t>(tensor.data, count, tensor.qnt_info.zero_point,
                                      tensor.qnt_info.scale, dst);
                return true;
            case FFTensorDataType::FLOAT32: {
                const float* src = static_cast<const float*>(tensor.data);
                std::copy(src, src + count, dst);
                return true;
            }
            case FFTensorDataType::FLOAT16: {
                const auto* src = static_cast<const rknpu2::float16*>(tensor.data);
                for (size_t i = 0; i < count; ++i)
                    dst[i] = static_cast<float>(src[i]);
                return true;
            }
            default:
                return false;
        }
    }

    // Clamped 1025-entry exp() LUT over [-8, 8] with linear interpolation.
    // DFL softmax inputs are max-shifted (always <= 0) and weights below exp(-8)
    // are irrelevant to the expectation, so clamping keeps the box error under
    // 0.1 source pixel while replacing 64 expf() calls per candidate, the
    // largest single cost of candidate decoding measured on the RK3588 A76.
    inline const std::array<float, 1025>& expLut()
    {
        static const std::array<float, 1025> lut = [] {
            std::array<float, 1025> table{};
            for (size_t i = 0; i < table.size(); ++i)
                table[i] = std::exp(-8.0f + static_cast<float>(i) / 64.0f);
            return table;
        }();
        return lut;
    }

    inline float lutExp(float x)
    {
        if (x <= -8.0f)
            return 0.0f;
        const float pos = (x + 8.0f) * 64.0f;
        const int index = std::min(1023, static_cast<int>(pos));
        const float frac = pos - static_cast<float>(index);
        const auto& lut = expLut();
        return lut[index] + (lut[index + 1] - lut[index]) * frac;
    }

    inline void computeDflFast(const float* tensor, int dfl_len, float* box)
    {
        for (int b = 0; b < 4; ++b) {
            const float* row = tensor + b * dfl_len;
            float max_value = row[0];
            for (int i = 1; i < dfl_len; ++i)
                max_value = std::max(max_value, row[i]);

            float exp_sum = 0.0f;
            float acc_sum = 0.0f;
            for (int i = 0; i < dfl_len; ++i) {
                const float value = lutExp(row[i] - max_value);
                exp_sum += value;
                acc_sum += value * static_cast<float>(i);
            }
            box[b] = exp_sum > 0.0f ? acc_sum / exp_sum : 0.0f;
        }
    }

    // Class argmax by scanning the [1,C,H,W] score tensor one contiguous class
    // plane at a time and keeping a per-cell running best. The per-cell strided
    // walk over C interleaved planes the previous code performed is prefetch
    // hostile and dominated the whole postprocess on the RK3588; plane-major
    // order streams each plane linearly, auto-vectorizes (compare + select over
    // adjacent arrays) and reproduces the exact same winner: strict '>' keeps the
    // lowest class index on ties and the accept test is the same >= bound /
    // > threshold the per-cell scan used. Cells that fail never touch the DFL or
    // mask-coefficient tensors.
    template <typename T>
    void scanPlanesRaw(const FFTensor& score_tensor, int classes, int grid_size,
                       int64_t bound, std::vector<int64_t>& best_raw,
                       std::vector<int32_t>& best_class)
    {
        const T* data = static_cast<const T*>(score_tensor.data);
        best_raw.assign(static_cast<size_t>(grid_size), bound - 1);
        best_class.assign(static_cast<size_t>(grid_size), -1);
        for (int cls = 0; cls < classes; ++cls) {
            const T* plane = data + static_cast<size_t>(cls) * grid_size;
            const int32_t cls_index = cls;
            for (int cell = 0; cell < grid_size; ++cell) {
                const int64_t value = static_cast<int64_t>(plane[cell]);
                if (value > best_raw[static_cast<size_t>(cell)]) {
                    best_raw[static_cast<size_t>(cell)] = value;
                    best_class[static_cast<size_t>(cell)] = cls_index;
                }
            }
        }
    }

    template <typename T>
    void scanPlanesFloat(const FFTensor& score_tensor, int classes, int grid_size,
                         float threshold, std::vector<float>& best_score,
                         std::vector<int32_t>& best_class)
    {
        const T* data = static_cast<const T*>(score_tensor.data);
        best_score.assign(static_cast<size_t>(grid_size), threshold);
        best_class.assign(static_cast<size_t>(grid_size), -1);
        for (int cls = 0; cls < classes; ++cls) {
            const T* plane = data + static_cast<size_t>(cls) * grid_size;
            for (int cell = 0; cell < grid_size; ++cell) {
                const float value = static_cast<float>(plane[cell]);
                if (value > best_score[static_cast<size_t>(cell)]) {
                    best_score[static_cast<size_t>(cell)] = value;
                    best_class[static_cast<size_t>(cell)] = cls;
                }
            }
        }
    }

    void collectCandidates(const FFTensor& box_tensor,
                           const FFTensor& score_tensor,
                           const FFTensor& /*score_sum_tensor*/,
                           const FFTensor& segment_tensor,
                           int model_width,
                           int model_height,
                           float threshold,
                           std::vector<Candidate>& candidates,
                           std::vector<int64_t>& scan_best_raw,
                           std::vector<float>& scan_best_score,
                           std::vector<int32_t>& scan_best_class)
    {
        const int grid_height = box_tensor.shape[2];
        const int grid_width = box_tensor.shape[3];
        const int grid_size = grid_height * grid_width;
        const int stride = model_height / grid_height;
        const int dfl_length = box_tensor.shape[1] / 4;
        const int class_count = score_tensor.shape[1];

        TensorReader boxes{box_tensor};
        TensorReader segments{segment_tensor};
        const RawThreshold score_filter(score_tensor, threshold);
        std::vector<float> dfl(static_cast<size_t>(dfl_length) * 4);

        // The class-score sum prefilter is redundant once the plane scan is
        // cheap: a cell whose score sum is below the threshold has every single
        // class below it as well, so the argmax accept test alone reproduces the
        // same candidate set.
        if (score_filter.active) {
            const int64_t bound = score_filter.bound;
            switch (score_tensor.type) {
                case FFTensorDataType::INT8:
                    scanPlanesRaw<int8_t>(score_tensor, class_count, grid_size,
                                          bound, scan_best_raw, scan_best_class);
                    break;
                case FFTensorDataType::UINT8:
                    scanPlanesRaw<uint8_t>(score_tensor, class_count, grid_size,
                                           bound, scan_best_raw, scan_best_class);
                    break;
                case FFTensorDataType::INT16:
                    scanPlanesRaw<int16_t>(score_tensor, class_count, grid_size,
                                           bound, scan_best_raw, scan_best_class);
                    break;
                case FFTensorDataType::UINT16:
                    scanPlanesRaw<uint16_t>(score_tensor, class_count, grid_size,
                                            bound, scan_best_raw, scan_best_class);
                    break;
                case FFTensorDataType::INT32:
                    scanPlanesRaw<int32_t>(score_tensor, class_count, grid_size,
                                           bound, scan_best_raw, scan_best_class);
                    break;
                case FFTensorDataType::UINT32:
                    scanPlanesRaw<uint32_t>(score_tensor, class_count, grid_size,
                                            bound, scan_best_raw, scan_best_class);
                    break;
                default:
                    break;
            }
        } else if (score_tensor.type == FFTensorDataType::FLOAT16) {
            scanPlanesFloat<rknpu2::float16>(score_tensor, class_count, grid_size,
                                             threshold, scan_best_score,
                                             scan_best_class);
        } else {
            scanPlanesFloat<float>(score_tensor, class_count, grid_size,
                                   threshold, scan_best_score, scan_best_class);
        }

        for (int row = 0; row < grid_height; ++row) {
            for (int col = 0; col < grid_width; ++col) {
                const size_t cell = static_cast<size_t>(row * grid_width + col);

                int best_class = -1;
                float best_score = threshold;
                if (score_filter.active) {
                    best_class = scan_best_class[cell];
                    if (best_class < 0)
                        continue;
                    best_score = score_filter.dequantize(scan_best_raw[cell]);
                } else {
                    best_score = scan_best_score[cell];
                    best_class = scan_best_class[cell];
                    if (best_class < 0)
                        continue;
                }

                const size_t box_offset = cell;
                for (int k = 0; k < dfl_length * 4; ++k)
                    dfl[static_cast<size_t>(k)] = boxes.at(static_cast<size_t>(k) * grid_size + box_offset);

                float distances[4];
                computeDflFast(dfl.data(), dfl_length, distances);

                Candidate candidate;
                candidate.x = (-distances[0] + col + 0.5f) * stride;
                candidate.y = (-distances[1] + row + 0.5f) * stride;
                const float right = (distances[2] + col + 0.5f) * stride;
                const float bottom = (distances[3] + row + 0.5f) * stride;
                candidate.width = right - candidate.x;
                candidate.height = bottom - candidate.y;
                candidate.score = best_score;
                candidate.class_id = best_class;
                for (int k = 0; k < kMaskChannels; ++k) {
                    candidate.mask_coeff[static_cast<size_t>(k)] = segments.at(static_cast<size_t>(k) * grid_size + cell);
                }
                candidates.push_back(candidate);
            }
        }
    }

    // Optional per-stage timing (set FF_SEG_PROFILE=1): a steady-state process
    // like a video pipeline must know whether candidate decoding, the ROI matmul
    // or the mask resampling dominates before being tuned further.
    inline bool segProfileEnabled()
    {
        return std::getenv("FF_SEG_PROFILE") != nullptr;
    }

    struct SegProfiler {
        bool active = segProfileEnabled();
        std::chrono::steady_clock::time_point frame_start;
        double collect_us = 0.0;
        double nms_us = 0.0;
        double matmul_us = 0.0;
        double resample_us = 0.0;
        long detections = 0;
        long mask_pixels = 0;
        long roi_pixels = 0;
        long candidates_count = 0;

        explicit SegProfiler()
            : frame_start(std::chrono::steady_clock::now())
        {
        }

        void report()
        {
            if (!active)
                return;
            const auto now = std::chrono::steady_clock::now();
            const double total_us = std::chrono::duration<double, std::micro>(
                                        now - frame_start)
                                        .count();
            ff_info_m("SEG_PROFILE total=%.0fus collect=%.0fus nms=%.0fus "
                      "matmul=%.0fus resample=%.0fus cands=%ld keep=%ld "
                      "roi_px=%ld mask_px=%ld\n",
                      total_us, collect_us, nms_us, matmul_us, resample_us,
                      candidates_count, detections, roi_pixels, mask_pixels);
        }
    };

}  // namespace

ModuleInferRKNN2Yolov8Seg::ModuleInferRKNN2Yolov8Seg(
    const std::string& module_name,
    const std::string& model_path,
    const std::string& label_path,
    float conf_threshold,
    float nms_threshold)
    : ModuleInferRKNN2(module_name, model_path, label_path),
      _conf_threshold(conf_threshold),
      _nms_threshold(nms_threshold)
{
}

ModuleInferRKNN2Yolov8Seg::~ModuleInferRKNN2Yolov8Seg()
{
    stop();
}

void ModuleInferRKNN2Yolov8Seg::postprocess(
    const std::vector<FFTensor>& output_tensors,
    const std::shared_ptr<MediaBuffer>& input_buffer)
{
    auto* infer_buffer = dynamic_cast<InferBuffer*>(input_buffer.get());
    if (infer_buffer == nullptr) {
        ff_error_m("Invalid input buffer, not an InferBuffer.\n");
        return;
    }

    infer_buffer->targets.clear();
    if (_labels.empty()) {
        ff_error_m("Invalid YOLOv8 segmentation labels\n");
        return;
    }

    // The optimized rknn_model_zoo graph exposes box/score/sum/coeff for each
    // of the three strides, followed by one [1,32,160,160] prototype tensor.
    if (output_tensors.size() != kBranchCount * kOutputsPerBranch + 1) {
        ff_error_m("YOLOv8 segmentation expects 13 output tensors, got %zu\n",
                   output_tensors.size());
        return;
    }

    const FFTensor& proto_tensor = output_tensors.back();
    if (proto_tensor.shape.size() != 4 || proto_tensor.shape[0] != 1
        || proto_tensor.shape[1] != kMaskChannels
        || proto_tensor.shape[2] <= 0 || proto_tensor.shape[3] <= 0) {
        ff_error_m("Invalid YOLOv8 segmentation prototype tensor shape\n");
        return;
    }

    const int proto_height = proto_tensor.shape[2];
    const int proto_width = proto_tensor.shape[3];
    const int proto_area = proto_height * proto_width;
    if (!validTensor(proto_tensor, kMaskChannels, proto_height, proto_width)) {
        ff_error_m("Invalid YOLOv8 segmentation prototype tensor\n");
        return;
    }

    SegProfiler profiler;
    std::vector<Candidate> candidates;
    candidates.reserve(512);
    const auto collect_start = std::chrono::steady_clock::now();
    for (int branch = 0; branch < kBranchCount; ++branch) {
        const int base = branch * kOutputsPerBranch;
        const FFTensor& box = output_tensors[base];
        const FFTensor& score = output_tensors[base + 1];
        const FFTensor& score_sum = output_tensors[base + 2];
        const FFTensor& segment = output_tensors[base + 3];

        if (box.shape.size() != 4 || box.shape[0] != 1
            || box.shape[1] <= 0 || box.shape[1] % 4 != 0
            || box.shape[2] <= 0 || box.shape[3] <= 0) {
            ff_error_m("Invalid YOLOv8 segmentation box tensor shape\n");
            return;
        }

        const int grid_height = box.shape[2];
        const int grid_width = box.shape[3];
        if (_height <= 0 || _width <= 0 || _height % grid_height != 0
            || _width % grid_width != 0
            || _height / grid_height != _width / grid_width) {
            ff_error_m("Unsupported YOLOv8 segmentation output stride\n");
            return;
        }
        if (score.shape.size() != 4 || score.shape[1] != static_cast<int>(_labels.size())
            || !validTensor(box, box.shape[1], grid_height, grid_width)
            || !validTensor(score, score.shape[1], grid_height, grid_width)
            || !validTensor(score_sum, 1, grid_height, grid_width)
            || !validTensor(segment, kMaskChannels, grid_height, grid_width)) {
            ff_error_m("Invalid YOLOv8 segmentation output tensor contract\n");
            return;
        }

        collectCandidates(box, score, score_sum, segment, _width, _height,
                          _conf_threshold, candidates, _scan_best_raw,
                          _scan_best_score, _scan_best_class);
    }

    profiler.candidates_count = static_cast<long>(candidates.size());
    profiler.collect_us = std::chrono::duration<double, std::micro>(
                              std::chrono::steady_clock::now() - collect_start)
                              .count();
    if (candidates.empty()) {
        profiler.report();
        return;
    }

    const auto nms_start = std::chrono::steady_clock::now();
    std::vector<int> order(candidates.size());
    std::iota(order.begin(), order.end(), 0);
    std::sort(order.begin(), order.end(), [&](int a, int b) {
        return candidates[static_cast<size_t>(a)].score
               > candidates[static_cast<size_t>(b)].score;
    });

    std::vector<uint8_t> suppressed(candidates.size(), 0);
    std::vector<int> keep;
    keep.reserve(std::min(kMaxDetections, candidates.size()));
    for (size_t i = 0; i < order.size() && keep.size() < kMaxDetections; ++i) {
        const int current = order[i];
        if (suppressed[static_cast<size_t>(current)] != 0)
            continue;
        keep.push_back(current);
        const Candidate& current_candidate = candidates[static_cast<size_t>(current)];
        for (size_t j = i + 1; j < order.size(); ++j) {
            const int next = order[j];
            if (suppressed[static_cast<size_t>(next)] != 0
                || candidates[static_cast<size_t>(next)].class_id
                       != current_candidate.class_id)
                continue;
            if (overlap(current_candidate, candidates[static_cast<size_t>(next)])
                > _nms_threshold)
                suppressed[static_cast<size_t>(next)] = 1;
        }
    }

    profiler.nms_us = std::chrono::duration<double, std::micro>(
                          std::chrono::steady_clock::now() - nms_start)
                          .count();
    profiler.detections = static_cast<long>(keep.size());

    const auto image_para = input_buffer->getImagePara();
    if (image_para.width == 0 || image_para.height == 0) {
        profiler.report();
        return;
    }

    // Fast path for the common INT8 prototype: skip the full-surface float
    // dequantization entirely and fuse dequantization into the per-box ROI
    // matmul below, so only the prototype pixels covered by a detection are
    // ever touched. Other tensor types fall back to a one-shot float block.
    const bool fused_int8_proto = proto_tensor.type == FFTensorDataType::INT8
                                  && proto_tensor.qnt_info.scale > 0.0f;
    const size_t proto_elements = static_cast<size_t>(kMaskChannels)
                                  * static_cast<size_t>(proto_area);
    if (!fused_int8_proto) {
        _proto_matrix.resize(proto_elements);
        if (!dequantRange(proto_tensor, _proto_matrix.data(), proto_elements)) {
            TensorReader proto_reader{proto_tensor};
            for (size_t i = 0; i < proto_elements; ++i)
                _proto_matrix[i] = proto_reader.at(i);
        }
    }

    const float safe_scale = _scale > 0.0f ? _scale : 1.0f;
    for (size_t row = 0; row < keep.size(); ++row) {
        const Candidate& candidate = candidates[static_cast<size_t>(keep[row])];
        const int model_left = clamp(std::floor(candidate.x), 0, _width);
        const int model_top = clamp(std::floor(candidate.y), 0, _height);
        const int model_right = clamp(std::ceil(candidate.x + candidate.width), 0, _width);
        const int model_bottom = clamp(std::ceil(candidate.y + candidate.height), 0, _height);
        if (model_right <= model_left || model_bottom <= model_top)
            continue;

        const int left = clamp(model_left / safe_scale, 0,
                               static_cast<int>(image_para.width));
        const int top = clamp(model_top / safe_scale, 0,
                              static_cast<int>(image_para.height));
        const int right = clamp(model_right / safe_scale, 0,
                                static_cast<int>(image_para.width));
        const int bottom = clamp(model_bottom / safe_scale, 0,
                                 static_cast<int>(image_para.height));
        if (right <= left || bottom <= top
            || candidate.class_id < 0
            || static_cast<size_t>(candidate.class_id) >= _labels.size())
            continue;

        // Prototype region covering the detection box.
        const int sx1 = std::max(0, std::min(proto_width - 1,
                                             model_left * proto_width / _width));
        const int sy1 = std::max(0, std::min(proto_height - 1,
                                             model_top * proto_height / _height));
        const int sx2 = std::max(sx1 + 1, std::min(proto_width,
                                                   (model_right * proto_width + _width - 1) / _width));
        const int sy2 = std::max(sy1 + 1, std::min(proto_height,
                                                   (model_bottom * proto_height + _height - 1) / _height));
        const int roi_width = sx2 - sx1;
        const int roi_height = sy2 - sy1;

        const int mask_width = right - left;
        const int mask_height = bottom - top;

        const auto matmul_start = std::chrono::steady_clock::now();
        // Fused coefficient x prototype matmul restricted to the box ROI:
        // channel-outer accumulation keeps every memory access contiguous,
        // and skipping the ~15/16 of the prototype outside the box removes
        // most of the work the previous full-surface cv::gemm performed.
        // For INT8 prototypes the dequantization is fused in as well:
        // coeff * ((raw - zp) * scale) == (coeff*scale) * raw + const, so
        // the inner loop is a single FMA and the per-channel constant is
        // applied once to the finished ROI.
        _mask_logits.assign(static_cast<size_t>(roi_width) * roi_height, 0.0f);
        const float* coeff = candidate.mask_coeff.data();
        if (fused_int8_proto) {
            const auto* proto_raw = static_cast<const int8_t*>(proto_tensor.data);
            const float proto_scale = proto_tensor.qnt_info.scale;
            const float proto_zp = static_cast<float>(proto_tensor.qnt_info.zero_point);
            float constant = 0.0f;
            for (int channel = 0; channel < kMaskChannels; ++channel) {
                const float weight = coeff[channel] * proto_scale;
                constant -= weight * proto_zp;
                const int8_t* src = proto_raw
                                    + static_cast<size_t>(channel) * proto_area
                                    + static_cast<size_t>(sy1) * proto_width + sx1;
                float* dst = _mask_logits.data();
                for (int y = 0; y < roi_height;
                     ++y, src += proto_width, dst += roi_width) {
                    for (int x = 0; x < roi_width; ++x)
                        dst[x] += weight * static_cast<float>(src[x]);
                }
            }
            if (constant != 0.0f) {
                float* dst = _mask_logits.data();
                const size_t roi_pixels
                    = static_cast<size_t>(roi_width) * roi_height;
                for (size_t i = 0; i < roi_pixels; ++i)
                    dst[i] += constant;
            }
        } else {
            for (int channel = 0; channel < kMaskChannels; ++channel) {
                const float weight = coeff[channel];
                const float* src = _proto_matrix.data()
                                   + static_cast<size_t>(channel) * proto_area
                                   + static_cast<size_t>(sy1) * proto_width + sx1;
                float* dst = _mask_logits.data();
                for (int y = 0; y < roi_height;
                     ++y, src += proto_width, dst += roi_width) {
                    for (int x = 0; x < roi_width; ++x)
                        dst[x] += weight * src[x];
                }
            }
        }

        profiler.matmul_us += std::chrono::duration<double, std::micro>(
                                  std::chrono::steady_clock::now() - matmul_start)
                                  .count();
        profiler.roi_pixels += static_cast<long>(roi_width) * roi_height;
        profiler.mask_pixels += static_cast<long>(mask_width) * mask_height;
        const auto resample_start = std::chrono::steady_clock::now();

        // Threshold at ROI resolution first, then upscale the binary mask
        // with 8.8 fixed-point bilinear: the logit zero-crossing is resolved
        // over a few hundred ROI pixels instead of the full-resolution mask,
        // and the per-mask-pixel cost drops to integer table lookups. The
        // boundary can move by at most one ROI pixel versus sampling the raw
        // logits directly, which is imperceptible under the overlay.
        _mask_bitmap.assign(static_cast<size_t>(roi_width) * roi_height, 0);
        {
            const float* logits = _mask_logits.data();
            uint8_t* bitmap = _mask_bitmap.data();
            const size_t roi_pixels = static_cast<size_t>(roi_width) * roi_height;
            for (size_t i = 0; i < roi_pixels; ++i)
                bitmap[i] = logits[i] > 0.0f ? 255 : 0;
        }

        _sample_x_low.resize(static_cast<size_t>(mask_width));
        _sample_x_high.resize(static_cast<size_t>(mask_width));
        _sample_x_frac.resize(static_cast<size_t>(mask_width));
        for (int dx = 0; dx < mask_width; ++dx) {
            const float sx = (dx + 0.5f) * roi_width / mask_width - 0.5f;
            const int x0 = std::min(roi_width - 1, std::max(0,
                                                            static_cast<int>(std::floor(sx))));
            _sample_x_low[static_cast<size_t>(dx)] = x0;
            _sample_x_high[static_cast<size_t>(dx)] = std::min(x0 + 1, roi_width - 1);
            const float frac = std::min(1.0f, std::max(0.0f, sx - static_cast<float>(x0)));
            _sample_x_frac[static_cast<size_t>(dx)] = static_cast<int32_t>(frac * 256.0f);
        }

        infer_buffer->targets.emplace_back(
            left, top, mask_width, mask_height,
            candidate.class_id, candidate.score,
            _labels[static_cast<size_t>(candidate.class_id)]);
        auto& mask = infer_buffer->targets.back().mask;
        mask.resize(static_cast<size_t>(mask_width) * mask_height);
        const uint8_t* bitmap = _mask_bitmap.data();
        for (int dy = 0; dy < mask_height; ++dy) {
            const float sy = (dy + 0.5f) * roi_height / mask_height - 0.5f;
            const int y0 = std::min(roi_height - 1, std::max(0,
                                                             static_cast<int>(std::floor(sy))));
            const int y1 = std::min(y0 + 1, roi_height - 1);
            const float y_frac = std::min(1.0f, std::max(0.0f, sy - static_cast<float>(y0)));
            const int32_t y_frac8 = static_cast<int32_t>(y_frac * 256.0f);
            const uint8_t* row0 = bitmap + static_cast<size_t>(y0) * roi_width;
            const uint8_t* row1 = bitmap + static_cast<size_t>(y1) * roi_width;
            uint8_t* destination = mask.data() + static_cast<size_t>(dy) * mask_width;
            for (int dx = 0; dx < mask_width; ++dx) {
                const int32_t x0 = _sample_x_low[static_cast<size_t>(dx)];
                const int32_t x1 = _sample_x_high[static_cast<size_t>(dx)];
                const int32_t fx = _sample_x_frac[static_cast<size_t>(dx)];
                const int32_t top_value = row0[x0] + (((row0[x1] - row0[x0]) * fx) >> 8);
                const int32_t bottom_value = row1[x0] + (((row1[x1] - row1[x0]) * fx) >> 8);
                const int32_t value = top_value + (((bottom_value - top_value) * y_frac8) >> 8);
                destination[dx] = value >= 128 ? 255 : 0;
            }
        }
        profiler.resample_us += std::chrono::duration<double, std::micro>(
                                    std::chrono::steady_clock::now() - resample_start)
                                    .count();
    }
    profiler.report();
}

}  // namespace FFMedia
