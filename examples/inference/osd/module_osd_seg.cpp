#include "module_osd_seg.hpp"

#include <algorithm>
#include <array>
#include <vector>

#include <opencv2/imgproc.hpp>

namespace FFMedia
{
namespace
{

    const std::array<cv::Vec3b, 20> kColors = {{{56, 56, 255}, {97, 39, 255}, {181, 56, 255}, {255, 56, 56}, {255, 157, 151}, {255, 112, 31}, {255, 178, 29}, {207, 210, 49}, {72, 249, 10}, {23, 204, 146}, {52, 153, 168}, {0, 194, 255}, {147, 69, 52}, {255, 115, 100}, {236, 24, 0}, {255, 56, 232}, {133, 0, 82}, {255, 56, 203}, {255, 149, 200}, {255, 55, 55}}};

}  // namespace

ModuleOsdSeg::ModuleOsdSeg(const std::string& name)
    : ModuleOsd(name)
{
}

ModuleOsdSeg::~ModuleOsdSeg()
{
}

void ModuleOsdSeg::osd(std::shared_ptr<InferBuffer>& buffer)
{
    if (!buffer || !buffer->getActiveData())
        return;

    const auto image_param = buffer->getImagePara();
    cv::Mat image(image_param.height, image_param.width, CV_8UC3,
                  buffer->getActiveData(), static_cast<size_t>(image_param.hstride) * 3);

    // Every target carries its own binary mask already cropped to its
    // rectangle: no resize, no threshold and no float intermediate here.
    // The semi-transparent fill (30% class color + 70% background, same
    // blending as 0.3*Scalar + 0.7*ROI references) is fused into a single
    // integer read-modify-write pass that touches masked pixels only, and
    // the instance outline is traced on the image ROI in place.
    const int image_right = static_cast<int>(image_param.width);
    const int image_bottom = static_cast<int>(image_param.height);
    for (auto& target : buffer->targets) {
        if (target.width <= 0 || target.height <= 0
            || target.class_id < 0
            || target.mask.size() < static_cast<size_t>(target.width)
                                        * static_cast<size_t>(target.height))
            continue;

        const int left = std::max(0, target.x);
        const int top = std::max(0, target.y);
        const int right = std::min(image_right, target.x + target.width);
        const int bottom = std::min(image_bottom, target.y + target.height);
        if (right <= left || bottom <= top)
            continue;

        const cv::Vec3b color = kColors[static_cast<size_t>(target.class_id)
                                        % kColors.size()];
        cv::Mat roi = image(cv::Rect(left, top, right - left, bottom - top));
        cv::Mat mask_roi(bottom - top, right - left, CV_8UC1,
                         target.mask.data()
                             + static_cast<size_t>(top - target.y) * target.width
                             + static_cast<size_t>(left - target.x),
                         static_cast<size_t>(target.width));

        for (int y = 0; y < roi.rows; ++y) {
            const uint8_t* mask_row = mask_roi.ptr<uint8_t>(y);
            auto* image_row = roi.ptr<cv::Vec3b>(y);
            for (int x = 0; x < roi.cols; ++x) {
                if (mask_row[x] == 0)
                    continue;
                image_row[x][0] = static_cast<uint8_t>((image_row[x][0] * 7 + color[0] * 3) / 10);
                image_row[x][1] = static_cast<uint8_t>((image_row[x][1] * 7 + color[1] * 3) / 10);
                image_row[x][2] = static_cast<uint8_t>((image_row[x][2] * 7 + color[2] * 3) / 10);
            }
        }

        // Solid instance outline. RETR_EXTERNAL + CHAIN_APPROX_SIMPLE is the
        // cheapest trace and RETR_CCOMP hole hierarchy is not needed.
        std::vector<std::vector<cv::Point>> contours;
        cv::findContours(mask_roi, contours, cv::RETR_EXTERNAL,
                         cv::CHAIN_APPROX_SIMPLE);
        if (!contours.empty())
            cv::drawContours(roi, contours, -1,
                             cv::Scalar(color[0], color[1], color[2]), 2, cv::LINE_8);
    }

    // Keep the standard target rectangle, label and track-history rendering.
    ModuleOsd::osd(buffer);
}

}  // namespace FFMedia
