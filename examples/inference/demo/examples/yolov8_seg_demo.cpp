#include "module/vi/module_fileReader.hpp"
#include "module/vp/module_mppdec.hpp"
#include "infer/module_infer_rknn2_yolov8_seg.hpp"
#include "osd/module_osd_seg.hpp"

#include <opencv2/core/core.hpp>
#include <opencv2/highgui/highgui.hpp>

using namespace FFMedia;

int main(int argc, char** argv)
{
    if (argc != 4) {
        ff_error("Usage: %s <video> <model.rknn> <labels.txt>", argv[0]);
        return 1;
    }

    auto src = std::make_shared<ModuleFileReader>(argv[1], true);
    int ret = src->init();
    if (ret < 0) {
        ff_error("Failed to init file reader module\n");
        return ret;
    }

    auto mpp_dec = std::make_shared<ModuleMppDec>();
    ret = mpp_dec->connectProducer(src);
    if (ret < 0) {
        ff_error("Failed to connect producer for mpp decoder module\n");
        return ret;
    }
    ret = mpp_dec->init();
    if (ret < 0) {
        ff_error("Failed to init mpp decoder module\n");
        return ret;
    }

    auto infer_module = std::make_shared<ModuleInferRKNN2Yolov8Seg>(
        "yolov8_seg_infer", argv[2], argv[3]);
    ret = infer_module->connectProducer(mpp_dec);
    if (ret < 0) {
        ff_error("Failed to connect producer for segmentation infer module\n");
        return ret;
    }
    ret = infer_module->init();
    if (ret < 0) {
        ff_error("Failed to init segmentation infer module\n");
        return ret;
    }

    auto osd_module = std::make_shared<ModuleOsdSeg>("yolov8_seg_osd");
    ret = osd_module->connectProducer(infer_module);
    if (ret < 0) {
        ff_error("Failed to connect producer for segmentation OSD module\n");
        return ret;
    }
    ret = osd_module->init();
    if (ret < 0) {
        ff_error("Failed to init segmentation OSD module\n");
        return ret;
    }

    osd_module->setMediaBufferProduceHooker(
        [](const std::string&, int, const std::shared_ptr<MediaBuffer>& buffer) {
            auto infer_buffer = std::dynamic_pointer_cast<InferBuffer>(buffer);
            if (!infer_buffer)
                return;

            const auto image_param = infer_buffer->getImagePara();
            cv::Mat image(image_param.height, image_param.width, CV_8UC3,
                          infer_buffer->getActiveData(),
                          static_cast<size_t>(image_param.hstride) * 3);
            cv::imshow("yolov8_seg_demo", image);
            cv::waitKey(1);
        });

    src->start();
    getchar();
    src->stop();
    return 0;
}
