/*
 * ModuleImageProcessor 图像混合示例: 背景线程 + 四路视频画中画。
 *
 *   视频文件 --+-> ModuleMppDec 0 -> blend 通道 1 (左上)
 *              +-> ModuleMppDec 1 -> blend 通道 2 (右上)
 *              +-> ModuleMppDec 2 -> blend 通道 3 (左下)
 *              +-> ModuleMppDec 3 -> blend 通道 4 (右下)
 *
 *   渐变背景图(独立线程按 30Hz 喂给主通道 0) --------+
 *                                                  +-> ModuleImageProcessor -> DRM 显示
 *
 * 工作方式(参考 multi_video_detect_track_demo):
 * - ModuleImageProcessor 只在主输入(通道 0)到达时渲染一帧, 因此背景线程的
 *   30Hz 节拍就是整块画布的输出节拍; 四路解码视频经 produce hook 注入
 *   blend 辅助通道, 处理器为每个通道缓存最新一帧。
 * - blend 通道由 setParameter("blend", ...) 动态创建, 视频流不经过
 *   connectProducer, 手动 receiveMediaBuffer() 指定通道 ID。
 * - 四路解码各用一个 Synchronize 按视频时钟节拍读取, 防止文件全速回灌。
 *
 * Usage: ./demo_image_blend <video-file>      按 Enter 停止。
 */

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <array>
#include <atomic>
#include <chrono>
#include <memory>
#include <thread>

#include "base/ff_log.h"
#include "base/pixel_fmt.hpp"
#include "base/video_buffer.hpp"
#include "module/ff_media_parameter.hpp"
#include "module/base_config.h"
#include "module/module_media.hpp"
#include "module/vi/module_fileReader.hpp"
#include "module/vp/module_imageProcessor.hpp"
#include "module/vp/module_mppdec.hpp"

#define TEST_DISPLAY
#ifdef TEST_DISPLAY
#include "module/vo/module_drmDisplay.hpp"
#endif

using namespace std;
using namespace FFMedia;

#define CANVAS_WIDTH  1920
#define CANVAS_HEIGHT 1080
#define CANVAS_FPS    30.0f

#define STREAM_COUNT 4
#define PIP_WIDTH    480
#define PIP_HEIGHT   270
#define PIP_MARGIN   100

/* 四路视频在画布四角的叠加区域 */
static const struct
{
    uint32_t x;
    uint32_t y;
} pip_rect[STREAM_COUNT] = {
    {PIP_MARGIN, PIP_MARGIN},
    {CANVAS_WIDTH - PIP_WIDTH - PIP_MARGIN, PIP_MARGIN},
    {PIP_MARGIN, CANVAS_HEIGHT - PIP_HEIGHT - PIP_MARGIN},
    {CANVAS_WIDTH - PIP_WIDTH - PIP_MARGIN, CANVAS_HEIGHT - PIP_HEIGHT - PIP_MARGIN},
};

// 配置一个 blend 图层: input_id 是该视频流注入的辅助通道。
static int configureBlendLayer(shared_ptr<ModuleImageProcessor> processor,
                               MediaChannelId inputId, int zOrder,
                               uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                               int alphaMode, double opacity = 1.0)
{
    ParameterObject sourceCrop({
        {"x", static_cast<int64_t>(0)},
        {"y", static_cast<int64_t>(0)},
        {"width", static_cast<int64_t>(0)},
        {"height", static_cast<int64_t>(0)},
    });
    ParameterObject destRect({
        {"x", static_cast<int64_t>(x)},
        {"y", static_cast<int64_t>(y)},
        {"width", static_cast<int64_t>(w)},
        {"height", static_cast<int64_t>(h)},
    });
    ParameterObject value({
        {"input-id", static_cast<int64_t>(inputId)},
        {"enabled", true},
        {"z-order", static_cast<int64_t>(zOrder)},
        {"source-crop", sourceCrop},
        {"destination-rect", destRect},
        {"opacity", opacity},
        {"rotation", 0},
        {"mirror", false},
        {"flip", false},
        {"alpha-mode", alphaMode},
    });
    return processor->setParameter("blend", value);
}

/* 生成整幅画布大小的渐变背景图, 可被处理器按 DMA-BUF 零拷贝导入。 */
static shared_ptr<VideoBuffer> createBackgroundImage(const ImagePara& para)
{
    auto buffer = make_shared<VideoBuffer>(VideoBuffer::DRM_BUFFER_CACHEABLE);
    buffer->allocBuffer(para);
    if (buffer->getBufFd() <= 0 || buffer->getSize() == 0
        || !buffer->getActiveData()) {
        return nullptr;
    }
    buffer->setMediaBufferType(BUFFER_TYPE_VIDEO);
    buffer->setMediaCodec(MEDIA_CODEC_VIDEO_RAW);
    buffer->setMediaChannelId(0);

    ff_info("background image: size(%u x %u), stride(%u x %u), format(%s), size %zu\n",
            para.width, para.height, para.hstride, para.vstride,
            v4l2GetFmtName(para.v4l2Fmt), buffer->getSize());

    auto* data = static_cast<uint8_t*>(buffer->getActiveData());
    const uint32_t xRange = para.width > 1 ? para.width - 1 : 1;
    const uint32_t yRange = para.height > 1 ? para.height - 1 : 1;
    for (uint32_t y = 0; y < para.height; y++) {
        uint8_t* row = data + static_cast<size_t>(y) * para.hstride * 3;
        for (uint32_t x = 0; x < para.width; x++) {
            row[x * 3 + 0] = static_cast<uint8_t>(30 + 200 * x / xRange);
            row[x * 3 + 1] = static_cast<uint8_t>(30 + 60 * y / yRange);
            row[x * 3 + 2] = static_cast<uint8_t>(90 + 150 * y / yRange);
        }
    }
    buffer->flushDrmBuf();
    return buffer;
}

/*
 * 背景喂图线程: 按 30Hz 把同一帧背景图送进处理器主通道(0), 驱动画布输出。
 */
class BackgroundFeeder
{
public:
    BackgroundFeeder(shared_ptr<ModuleImageProcessor> processor,
                     const ImagePara& para, float fps)
        : processor_(move(processor)), para_(para), fps_(fps)
    {
    }

    ~BackgroundFeeder() { stop(); }

    int init()
    {
        if (!processor_ || fps_ <= 0.0f)
            return -EINVAL;
        frame_ = createBackgroundImage(para_);
        return frame_ ? 0 : -ENOMEM;
    }

    void start()
    {
        running_ = true;
        thread_ = thread(&BackgroundFeeder::run, this);
    }

    void stop()
    {
        running_ = false;
        if (thread_.joinable())
            thread_.join();
    }


private:
    void run()
    {
        auto next = chrono::steady_clock::now();
        while (running_.load()) {
            next += interval();
            this_thread::sleep_until(next);

            /* 上一拍背景仍被处理器持有: GPU 落后了,
             * 丢弃本拍并重新对齐时钟 */
            if (frame_.use_count() > 1) {
                next = chrono::steady_clock::now();
                continue;
            }

            const int64_t pts = chrono::duration_cast<chrono::microseconds>(
                                    chrono::steady_clock::now().time_since_epoch())
                                    .count();
            frame_->setPUstimestamp(pts);
            frame_->setDUstimestamp(pts);
            processor_->receiveMediaBuffer(
                MediaBufferContext{frame_, MEDIA_CHANNEL_ID_DEFAULT});
        }
    }

    chrono::microseconds interval() const
    {
        return chrono::microseconds(
            max<int64_t>(1, llround(1000000.0 / fps_)));
    }

    shared_ptr<ModuleImageProcessor> processor_;
    ImagePara para_;
    float fps_;
    shared_ptr<VideoBuffer> frame_;
    atomic_bool running_{false};
    thread thread_;
};

int main(int argc, char** argv)
{
    if (argc < 2) {
        printf("Usage: %s <video-file>\n", argv[0]);
        return -1;
    }
    const char* videoPath = argv[1];
    int ret;

    /* 1. 一路文件扇出到四路解码, 四路播放同一文件 */
    auto fileReader = make_shared<ModuleFileReader>(videoPath, true);
    fileReader->setBufferCount(20);
    ret = fileReader->init();
    if (ret < 0) {
        ff_error("Failed to init file reader: %s\n", videoPath);
        return ret;
    }

    shared_ptr<ModuleMppDec> decoders[STREAM_COUNT];
    for (int i = 0; i < STREAM_COUNT; i++) {
        auto dec = make_shared<ModuleMppDec>();
        ret = dec->connectProducer(fileReader);
        if (ret < 0) {
            ff_error("Failed to connect decoder %d, ret: %d\n", i, ret);
            return ret;
        }
        dec->setBufferCount(10);
        ret = dec->init();
        if (ret < 0) {
            ff_error("Failed to init decoder %d, ret: %d\n", i, ret);
            return ret;
        }
        decoders[i] = dec;
    }

    /* 2. 创建图像处理器: 主输入(通道 0)与输出都是整块画布 */
    ImagePara canvasPara(CANVAS_WIDTH, CANVAS_HEIGHT,
                         ALIGN(CANVAS_WIDTH, 64), ALIGN(CANVAS_HEIGHT, 16),
                         V4L2_PIX_FMT_RGB24);
    auto processor = make_shared<ModuleImageProcessor>(canvasPara, canvasPara);
    processor->setBufferCount(3);
    processor->setInputBufferQueueSize(16);

    /* 3. 四路视频配置为 blend 通道 1..4, 分别叠加在画布四角 */
    for (int i = 0; i < STREAM_COUNT; i++) {
        ret = configureBlendLayer(processor,
                                  static_cast<MediaChannelId>(i + 1), i + 1,
                                  pip_rect[i].x, pip_rect[i].y,
                                  PIP_WIDTH, PIP_HEIGHT,
                                  0 /* opaque */);
        if (ret < 0) {
            ff_error("Configure blend layer %d failed, ret: %d\n", i, ret);
            return ret;
        }
        ff_info("blend layer %d: input channel %d, rect (%u, %u) %ux%u\n",
                i, i + 1, pip_rect[i].x, pip_rect[i].y, PIP_WIDTH, PIP_HEIGHT);
    }

    /* 4. 四路解码的输出经 produce hook 注入对应 blend 通道。
     *    ModuleImageProcessor 只在主输入到达时渲染, blend 输入仅刷新缓存,
     *    因此这里不使用 connectProducer, 而是手动指定通道 ID 送入。
     *    每路解码各用一个视频时钟 Synchronize 按视频节奏读取。 */
    for (int i = 0; i < STREAM_COUNT; i++) {
        auto sync = make_shared<Synchronize>(SYNCHRONIZETYPE_VIDEO);
        const MediaChannelId channelId = static_cast<MediaChannelId>(i + 1);
        const bool installed = decoders[i]->setMediaBufferProduceHooker(
            [processor, channelId, sync, i](
                const string&, int, const shared_ptr<MediaBuffer>& buffer) {
                const int delay = sync->updateVideo(buffer->getPUstimestamp(), 0);
                if (delay > 0)
                    this_thread::sleep_for(chrono::microseconds(delay));
                processor->receiveMediaBuffer(
                    MediaBufferContext{buffer, channelId});
            });
        if (!installed)
            ff_error("Failed to install produce hook on decoder %d\n", i);
    }

    ret = processor->init();
    if (ret < 0) {
        ff_error("Failed to init image processor, ret: %d\n", ret);
        return ret;
    }

    /* 5. 背景喂图线程(30Hz) */
    BackgroundFeeder feeder(processor, canvasPara, CANVAS_FPS);
    ret = feeder.init();
    if (ret < 0) {
        ff_error("Failed to init background feeder, ret: %d\n", ret);
        return ret;
    }

#ifdef TEST_DISPLAY
    /* 6. DRM 显示处理器合成的画布 */
    auto display = make_shared<ModuleDrmDisplay>(processor->getOutputImagePara());
    display->setPlanePara(V4L2_PIX_FMT_RGB24, 0,
                          PLANE_TYPE_OVERLAY_OR_PRIMARY, 0xFF, 1, 0);
    ret = display->connectProducer(processor);
    if (ret < 0) {
        ff_error("Failed to connect display, ret: %d\n", ret);
        return ret;
    }
    display->setPlaneDisplayMode(DrmDisplayPlane::SINGLE_WINDOW_DISPLAY);
    ret = display->init();
    if (ret < 0) {
        ff_error("Failed to init display, ret: %d\n", ret);
        return ret;
    }
#endif

    /* 7. 启动: 处理器(级联显示) -> 文件源(级联四路解码) -> 背景线程。
     *    背景线程的 30Hz 主输入驱动整块画布按 30fps 渲染输出。 */
    processor->start();
    fileReader->start();
    feeder.start();

    printf("Background feeder running at %.1f Hz. Press Enter to stop.\n",
           (double)CANVAS_FPS);
    getchar();

    /* 8. 停止: 先停背景线程, 再停源与处理器 */
    feeder.stop();
    fileReader->stop();
    processor->stop();
    return 0;
}
