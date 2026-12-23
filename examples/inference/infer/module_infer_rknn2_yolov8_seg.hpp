#pragma once

#include <vector>

#include "module_infer_rknn2.hpp"

namespace FFMedia
{

/** YOLOv8 segmentation postprocess for the optimized RKNN model-zoo graph. */
class ModuleInferRKNN2Yolov8Seg : public ModuleInferRKNN2
{
public:
    ModuleInferRKNN2Yolov8Seg(const std::string& module_name,
                              const std::string& model_path,
                              const std::string& label_path,
                              float conf_threshold = 0.25f,
                              float nms_threshold = 0.45f);
    ~ModuleInferRKNN2Yolov8Seg() override;

protected:
    void postprocess(const std::vector<FFTensor>& output_tensors,
                     const std::shared_ptr<MediaBuffer>& input_buffer) override;

private:
    float _conf_threshold;
    float _nms_threshold;

    // Postprocess scratch buffers reused across frames (the prototype block
    // alone is ~3.2MB; reallocating it per frame costs more than the math).
    std::vector<float> _proto_matrix;
    std::vector<float> _mask_logits;
    // Plane-scanning class argmax scratch (per branch grid).
    std::vector<int64_t> _scan_best_raw;
    std::vector<int32_t> _scan_best_class;
    std::vector<float> _scan_best_score;
    // ROI-resolution binary mask and the fixed-point bilinear tables.
    std::vector<uint8_t> _mask_bitmap;
    std::vector<int32_t> _sample_x_low;
    std::vector<int32_t> _sample_x_high;
    std::vector<int32_t> _sample_x_frac;
};

}  // namespace FFMedia
