# RKNN 推理示例

本目录基于 `ModuleInference`（RKNN NPU 推理模块）提供 YOLOv5 检测与跟踪示例，
覆盖四种典型接入方式和一个完整 Python 管线。

模块 API 说明见 [docs/ffmedia_api.md](../docs/ffmedia_api.md) 的 `ModuleInference` 小节；
运行时按需加载 `librknnrt.so`（见 [demo/Readme.md](../demo/Readme.md) 第 2 章依赖表）。

## 目录结构

```text
inference_pool/   推理线程池与批量推理辅助头文件
tracker/bytetrack ByteTrack 目标跟踪实现
yolov5/
  ├─ src/          C++ 示例（检测、多路检测、跟踪、RTSP 拉流检测）
  ├─ model/        各平台 rknn 模型：RK3562 / RK3566_RK3568 / RK3576 / RK3588
  │                及 coco_80_labels_list.txt
  └─ python/       Python 完整管线示例（main.py + yolov5.py）
```

模型必须与目标 SoC 匹配：RK3588 使用 `model/RK3588/yolov5s-640-640.rknn`，以此类推。

## 构建

源码仓库构建时由根 CMakeLists 在 `ENABLE_INFERENCE=ON`（默认开）时自动加入本目录，
生成到 `build/inference_examples/` 下；依赖 OpenCV 4 与 Eigen3 3.3：

```bash
cmake -S . -B build
cmake --build build -j$(nproc)
# 目标: demo_yolov5 demo_yolov5_extend demo_yolov5_track demo_multi_detector
```

也可单独构建（`find_package(FFMedia)` 自动发现仓库根的 SDK 输出）：

```bash
cmake -S inference_examples -B build-infer
cmake --build build-infer -j$(nproc)
```

## C++ 示例

```bash
# 文件输入检测（H.264 文件，窗口显示检测结果）
./build/inference_examples/demo_yolov5 \
    test.mp4 ./inference_examples/yolov5/model/RK3588/yolov5s-640-640.rknn \
    ./inference_examples/yolov5/model/coco_80_labels_list.txt

# RTSP 拉流检测
./build/inference_examples/demo_yolov5_extend \
    'rtsp://192.168.1.10:554/av_stream' <model_path> <label_path>

# 检测 + ByteTrack 跟踪
./build/inference_examples/demo_yolov5_track \
    test.mp4 <model_path> <label_path>

# 多路输入共享一个推理线程池
./build/inference_examples/demo_multi_detector \
    test.mp4 <model_path> <label_path>
```

四个示例的管线骨架均为：输入（FileReader/FFmpegDemux/RtspClient）-> MppDec ->
RGA 缩放到模型输入尺寸 -> ModuleInference -> 检测框绘制/跟踪 -> 显示或编码输出。
按 `Ctrl+C` 或界面提示退出。

## Python 示例

`yolov5/python/main.py` 是一条完整 Python 管线：
`ModuleFileReader -> ModuleMppDec -> ModuleRga -> ModuleInference(手动推理) -> ModuleMppEnc -> ModuleFileWriter`。

```bash
# 1. 构建并安装 ff_pymedia（见 demo/Readme.md 第 7 章）
# 2. 安装依赖
python3 -m pip install numpy opencv-python
# 3. 修改 main.py 顶部的 video_path / model_path / output_path 后运行
cd inference_examples/yolov5/python
python3 main.py
```

`yolov5.py` 中的 `inf_task()` 演示了如何从推理输出 `MediaBuffer` 解析检测框并用
OpenCV 绘制；`main.py` 演示了 `setMediaBufferProduceHooker` 三参数回调的用法。

## 常见问题

- 启动报无法加载 `librknnrt.so`：安装与 SoC 匹配的 RKNN 运行库，或通过系统
  库路径/`LD_LIBRARY_PATH` 指定。
- 推理报模型不匹配：确认 `model/<SoC>` 目录与目标平台一致。
- 画面无检测框：先确认输入视频正常解码显示，再确认 label 文件路径正确。
