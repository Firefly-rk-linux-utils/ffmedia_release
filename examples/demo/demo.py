#!/usr/bin/env python3
"""FFMedia 通用管线示例（demo/demo.cpp 的 Python 对应版本）。

按命令行动态组合 FFMedia 模块, 与 C++ 版保持相同的结构与行为:

  输入(vi):   ModuleCam / ModuleFileReader / ModuleRtspClient /
              ModuleRtmpClient(拉流) / ModuleFFmpegDemux / ModuleAlsaCapture
  处理(vp):   ModuleMppDec / ModuleRga 或 ModuleImageProcessor(--gl) /
              ModuleMppEnc / ModuleAacDec / ModuleAacEnc
  输出(vo):   ModuleDrmDisplay / ModuleRendererVideo / OpenCV窗口(--cvdisplay) /
              ModuleFileWriter / ModuleFFmpegMux / ModuleRecorder(--record) /
              ModuleRtspServer / ModuleRtmpServer / ModuleRtmpClient(推流) /
              ModuleGB28181Client / ModuleAlsaPlayBack

典型管线:

  输入源 -> [ModuleMppDec] -> [ModuleRga / ModuleImageProcessor(--gl)]
        +-> [ModuleDrmDisplay / ModuleRendererVideo / OpenCV窗口]   (RAW 显示)
        -> [ModuleMppEnc] -> 文件 / FFmpeg封装 / 分片录像 /
                            RTSP / RTMP 服务 / RTMP 推流 / GB28181

  ALSA 采集 -> ModuleAacEnc ----------------------------------^  (音频)
  输入源音频 -> ModuleAacDec -> ModuleAlsaPlayBack                (音频回放)

--count N 创建 N 套独立实例并分格显示。

用法:
  python3 demo.py <输入源> [选项]          # 与 C++ demo 一致的位置参数
  python3 demo.py -i <输入源> [选项]       # 兼容旧版 -i/--input-source
"""

import argparse
import copy
import math
import os
import re
import signal
import stat
import threading
import time
from functools import partial

import ff_pymedia as m

try:
    import cv2
    import numpy as np
except ImportError:
    cv2 = None
    np = None


class PipelineError(RuntimeError):
    pass


def check(ret, label):
    """统一的错误检查: 模块连接/初始化返回负数时抛出异常。"""
    if ret is not None and ret < 0:
        raise PipelineError("{} failed: {}".format(label, ret))
    return ret


def align(value, alignment):
    return (value + alignment - 1) & ~(alignment - 1)


# ---------------------------------------------------------------------------
# 1. 命令行配置
# ---------------------------------------------------------------------------

def parse_size(value):
    match = re.fullmatch(r"(\d+)[xX](\d+)", value)
    if not match:
        raise argparse.ArgumentTypeError("size must be WIDTHxHEIGHT")
    width, height = tuple(map(int, match.groups()))
    if width == 0 or height == 0:
        raise argparse.ArgumentTypeError("invalid size: {}".format(value))
    return width, height


def parse_encode_type(value):
    """'h264'/'h265'/'mjpeg'(兼容旧版数值 0/1/2) -> EncodeType。"""
    text = str(value).lower()
    legacy = {"0": "h264", "1": "h265", "2": "mjpeg"}
    text = legacy.get(text, text)
    if "264" in text:
        return m.EncodeType.ENCODE_TYPE_H264
    if "265" in text:
        return m.EncodeType.ENCODE_TYPE_H265
    if "jpeg" in text:
        return m.EncodeType.ENCODE_TYPE_MJPEG
    raise argparse.ArgumentTypeError("encode type: h264, h265 or mjpeg")


def parse_push_type(value):
    """'rtsp'/'rtmp'(兼容旧版数值 0/1) -> 是否 RTMP。"""
    text = str(value).lower()
    legacy = {"0": "rtsp", "1": "rtmp"}
    text = legacy.get(text, text)
    if text == "rtmp":
        return True
    if text == "rtsp":
        return False
    raise argparse.ArgumentTypeError("push type: rtsp or rtmp")


def parse_rtsp_transport(value):
    """'udp'/'tcp'/'multicast'(兼容旧版数值 0/1/2) -> RTSP_STREAM_TYPE。"""
    legacy = {"0": "udp", "1": "tcp", "2": "multicast"}
    text = legacy.get(str(value).lower(), str(value).lower())
    transports = {
        "udp": m.RTSP_STREAM_TYPE.RTSP_STREAM_TYPE_UDP,
        "tcp": m.RTSP_STREAM_TYPE.RTSP_STREAM_TYPE_TCP,
        "multicast": m.RTSP_STREAM_TYPE.RTSP_STREAM_TYPE_MULTICAST,
    }
    if text not in transports:
        raise argparse.ArgumentTypeError("rtsp transport: udp, tcp or multicast")
    return transports[text]


def rotation_from_degrees(value):
    rotations = {
        0: m.RgaRotate.RGA_ROTATE_NONE,
        1: m.RgaRotate.RGA_ROTATE_VFLIP,
        2: m.RgaRotate.RGA_ROTATE_HFLIP,
        90: m.RgaRotate.RGA_ROTATE_90,
        180: m.RgaRotate.RGA_ROTATE_180,
        270: m.RgaRotate.RGA_ROTATE_270,
    }
    if value not in rotations:
        raise argparse.ArgumentTypeError("unsupported rotation: {}".format(value))
    return rotations[value]


def gpu_rotation(rotation):
    """把 --rotate 参数映射为 ModuleImageProcessor 的 transform 字段。"""
    if rotation == m.RgaRotate.RGA_ROTATE_90:
        return 90, False, False
    if rotation == m.RgaRotate.RGA_ROTATE_180:
        return 180, False, False
    if rotation == m.RgaRotate.RGA_ROTATE_270:
        return 270, False, False
    if rotation == m.RgaRotate.RGA_ROTATE_VFLIP:
        return 0, False, True
    if rotation == m.RgaRotate.RGA_ROTATE_HFLIP:
        return 0, True, False
    return 0, False, False


def grid_layout(count):
    """计算把 count 个画面铺满一个矩形的网格布局, 返回 (cols, rows)。"""
    side = int(math.sqrt(count))
    if side * side >= count:
        return side, side
    if side * (side + 1) >= count:
        return side + 1, side
    return side + 1, side + 1


def indexed_filename(name, index):
    """多实例时为输出文件名追加实例序号: out.mp4 -> out_00.mp4。"""
    if not name:
        return name
    root, dot, extension = name.rpartition(".")
    if not dot or not root:
        return "{}_{:02d}".format(name, index)
    return "{}_{:02d}.{}".format(root, index, extension)


def instance_args(args, index, count):
    """按实例序号复制一份配置, 使每个实例的输出文件互不冲突。"""
    instance = copy.copy(args)
    if count > 1:
        instance.save_file = indexed_filename(args.save_file, index)
        instance.enmux = indexed_filename(args.enmux, index)
        instance.record = indexed_filename(args.record, index)
    return instance


def get_parameters():
    parser = argparse.ArgumentParser(
        description="Build a media pipeline from FFMedia module components",
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog="""Examples:
  # decode a file and show it on the drm plane
  python3 demo.py input.mp4 -d 0

  # transcode to h264 and save as mp4
  python3 demo.py input.mp4 -e h264 -m out.mp4

  # camera preview
  python3 demo.py /dev/video0 -i 1920x1080 -a NV12 -d 0

  # pull an rtsp stream over tcp and display with video clock
  python3 demo.py rtsp://host/path --rtsp-transport tcp -d 0 -s 0

  # segmented recording, 10s per segment, keep 6 segments
  python3 demo.py rtsp://host/path -e h264 --record clip_%04u.mp4 \\
      --record-segtime 10000 --record-keep 6
""")

    # 输入源: 位置参数或 -i(兼容旧版)
    parser.add_argument(
        "input_positional", nargs="?", metavar="input",
        help="input source: file, /dev/video*, rtsp/rtmp URL or FFmpeg input")
    parser.add_argument("-i", "--input-source", "--input_source",
                        help="same as the positional input (legacy form)")
    parser.add_argument("--input-size", type=parse_size,
                        help="raw/camera input size, WIDTHxHEIGHT")
    parser.add_argument("--input-format", default=None,
                        help="raw/camera input pixel format")

    # 输入与处理
    parser.add_argument("-o", "--output", type=parse_size,
                        help="processed image size, WIDTHxHEIGHT")
    parser.add_argument("-b", "--outputfmt", default=None,
                        help="processed image format, default same as input")
    parser.add_argument("-r", "--rotate", type=rotation_from_degrees,
                        default=m.RgaRotate.RGA_ROTATE_NONE,
                        help="0: none, 1: vflip, 2: hflip, 90/180/270: rotate")
    parser.add_argument("--dec-disabled", "--dec_disabled",
                        action="store_true",
                        help="do not insert ModuleMppDec for compressed input")
    parser.add_argument("-l", "--loop", action="store_true",
                        help="loop reading the media file")
    parser.add_argument("--count", type=int, default=1,
                        help="create N pipeline instances and tile the display")
    parser.add_argument("--gl", action="store_true",
                        help="use ModuleImageProcessor (EGL/GLES) instead of "
                             "RGA; the output hstride is aligned to 64 bytes")

    # 显示
    parser.add_argument("-d", "--drmdisplay", type=int, default=-1,
                        help="DRM plane id; 0 selects automatically")
    parser.add_argument("--connector", type=int, default=0)
    parser.add_argument("-z", "--zpos", type=int, default=0xFF)
    parser.add_argument("-x", "--x11display", action="store_true",
                        help="display using ModuleRendererVideo")
    parser.add_argument("-c", "--cvdisplay", type=int, default=0,
                        help="number of OpenCV windows (requires -b BGR24)")

    # 编码、保存与推流
    parser.add_argument("-e", "--encodetype", type=parse_encode_type,
                        default=None,
                        help="MPP encode type: h264, h265 or mjpeg")
    parser.add_argument("-f", "--save-file", "--save_file",
                        help="dump source output through an external consumer")
    parser.add_argument("-m", "--enmux",
                        help="write the pipeline tail to a file or URI")
    parser.add_argument("--record", metavar="PATTERN",
                        help="segmented recording with ModuleRecorder, "
                             "e.g. --record clip_%%04u.mp4")
    parser.add_argument("--record-segtime", "--record_segtime", type=int,
                        default=0, metavar="MS",
                        help="recorder segment duration in milliseconds")
    parser.add_argument("--record-keep", "--record_keep", type=int, default=0,
                        help="retained recorder segment count, 0 keeps all")
    parser.add_argument("-p", "--port", type=int, default=0,
                        help="enable RTSP/RTMP server on this port")
    parser.add_argument("--push-type", "--push_type", type=parse_push_type,
                        default=False,
                        help="inner server type: rtsp (default) or rtmp")
    parser.add_argument("--push-path", "--push_path", default=None,
                        help="inner server path, default /live/N")
    parser.add_argument("--rtmp-url", "--rtmp_url",
                        help="publish encoded output with ModuleRtmpClient")

    # FFmpeg
    parser.add_argument("--use-ffmpeg-demux", "--use_ffmpeg_demux",
                        nargs="?", const="", default=None, metavar="FORMAT",
                        help="use ModuleFFmpegDemux; optional input format")
    parser.add_argument("--use-ffmpeg-mux", "--use_ffmpeg_mux",
                        nargs="?", const="", default=None, metavar="FORMAT",
                        help="use ModuleFFmpegMux for -m output")

    # 网络输入
    parser.add_argument("--rtsp-transport", "--rtsp_transport",
                        type=parse_rtsp_transport,
                        default=m.RTSP_STREAM_TYPE.RTSP_STREAM_TYPE_UDP,
                        help="rtsp pull transport: udp, tcp or multicast")

    # 音频与同步
    parser.add_argument("--audio", action="store_true",
                        help="enable source audio for mux/push paths")
    parser.add_argument("--aplay", help="ALSA playback device")
    parser.add_argument("--arecord", help="ALSA capture device")
    parser.add_argument("-s", "--sync", type=int, choices=(-1, 0, 1, 2),
                        default=-1,
                        help="synchronizer type: 0 video, 1 audio, "
                             "2 absolute; -1 disables it")

    # GB28181 与其它
    parser.add_argument("--gb28181-user-id", "--gb28181_user_id")
    parser.add_argument("--gb28181-server-id", "--gb28181_server_id")
    parser.add_argument("--gb28181-server-realm", "--gb28181_server_realm",
                        default="ffmedia")
    parser.add_argument("--gb28181-server-ip", "--gb28181_server_ip")
    parser.add_argument("--gb28181-server-port", "--gb28181_server_port",
                        type=int, default=5060)
    parser.add_argument("--duration", type=float, default=0,
                        help="stop after N seconds; 0 waits for EOS or signal")

    args = parser.parse_args()
    args.input_source = args.input_source or args.input_positional
    if not args.input_source:
        parser.error("input source is not set")
    if args.duration < 0:
        parser.error("--duration must be non-negative")

    # GB28181 需要完整的注册信息, 在此给出明确错误而不是留到管线深处
    gb28181_requested = any((args.gb28181_user_id, args.gb28181_server_id,
                             args.gb28181_server_ip))
    if (gb28181_requested
            and not (args.gb28181_user_id and args.gb28181_server_id
                     and args.gb28181_server_ip)):
        parser.error("GB28181 requires --gb28181-user-id, "
                     "--gb28181-server-id and --gb28181-server-ip")

    if not args.record and (args.record_segtime > 0 or args.record_keep > 0):
        print("WARN: --record-segtime/--record-keep take effect only "
              "with --record")
    return args


# ---------------------------------------------------------------------------
# 2. 单个实例的管线构建
# ---------------------------------------------------------------------------

class Pipeline:
    """一套独立的媒体管线: 持有模块引用、源模块与生命周期。

    生产者持有消费者的强引用, 因此只需显式持有各源模块;
    raw_tail/audio_tail 用于后续挂接输出分支。
    """

    def __init__(self, stop_event):
        self.modules = []
        self.roots = []
        self.files = []
        self.stop_event = stop_event
        self.failed = False
        self.started = False
        # 与 C++ Pipeline 结构体对应
        self.video_source = None
        self.audio_source = None
        self.raw_tail = None
        self.audio_tail = None
        self.sync = None

    def initialize(self, module, label, producer=None, root=False,
                   additional_producers=()):
        # 在 init() 前保持 Python 包装存活, 失败时同样如此。
        self.modules.append(module)
        if producer is not None:
            check(module.connectProducer(producer),
                  "{} connectProducer({})".format(label, producer.getName()))
        for additional in additional_producers:
            check(module.connectProducer(additional),
                  "{} connectProducer({})".format(label, additional.getName()))
        check(module.init(), "{} init".format(label))
        if root:
            self.roots.append(module)
        return module

    def add_file(self, file_obj):
        self.files.append(file_obj)
        return file_obj

    def on_status(self, name, status):
        print("{} status changed to {}".format(name, status))
        if status == m.MediaStatus.ABNORMAL:
            self.failed = True
            self.stop_event.set()
        elif status == m.MediaStatus.EOS:
            self.stop_event.set()

    def start(self):
        for root in self.roots:
            root.setMediaStatusChangeHooker(self.on_status)
        for root in self.roots:
            root.start()
            root.dumpPipe()
        self.started = True


def stop_pipelines(pipelines):
    """并发停止所有实例的全部输入源(与 C++ 版一致)。

    stop() 会级联停止下游模块; 逐个实例串行停止时, 先停的实例会先停掉
    共享的下游模块(多实例输出), 导致其余实例的输出缓冲滞留在
    队列中, 拖慢整个退出流程, 因此必须在所有实例之间并发停止。
    """
    errors = []
    threads = []

    def stop_root(root):
        try:
            root.stop()
        except Exception as error:  # noqa: BLE001
            errors.append((root.getName(), error))

    for pipeline in pipelines:
        for root in pipeline.roots:
            thread = threading.Thread(target=stop_root, args=(root,))
            thread.start()
            threads.append(thread)
    for thread in threads:
        thread.join()
    for name, error in errors:
        print("Warning: failed to stop {}: {}".format(name, error))
    for pipeline in pipelines:
        for root in pipeline.roots:
            root.dumpPipeSummary()
        for file_obj in pipeline.files:
            file_obj.close()
        pipeline.files.clear()
        pipeline.started = False


def configure_input_para(module, args):
    if args.input_size is None and args.input_format is None:
        return
    para = m.ImagePara()
    if args.input_size is not None:
        para.width, para.height = args.input_size
        para.hstride, para.vstride = args.input_size
    if args.input_format is not None:
        para.v4l2Fmt = m.v4l2GetFmtByName(args.input_format)
        if para.v4l2Fmt == 0:
            raise PipelineError(
                "unsupported input format: {}".format(args.input_format))
    module.setOutputImagePara(para)


def create_video_source(pipeline, args):
    """按输入类型选择源模块:

      rtsp 前缀 -> ModuleRtspClient   rtmp 前缀 -> ModuleRtmpClient(拉流)
      字符设备  -> ModuleCam          普通文件   -> ModuleFileReader
      其它(URL/设备) 或 --use-ffmpeg-demux -> ModuleFFmpegDemux
    """
    source = args.input_source
    module = None

    if args.use_ffmpeg_demux is None:
        if source.startswith("rtsp"):
            print("input source: rtsp client")
            module = m.ModuleRtspClient(
                source, args.rtsp_transport, True, args.audio)
            module.setBufferCount(20)
        elif source.startswith("rtmp"):
            print("input source: rtmp client")
            module = m.ModuleRtmpClient(source)
            module.setBufferCount(20)
        else:
            try:
                mode = os.stat(source).st_mode
            except OSError:
                mode = 0
            if stat.S_ISCHR(mode):
                print("input source: v4l2 camera")
                module = m.ModuleCam(source)
                module.setBufferCount(8)
            elif stat.S_ISREG(mode):
                print("input source: file reader")
                module = m.ModuleFileReader(source, args.loop)
                module.setBufferCount(20)

    if module is None:
        # FFmpeg 可识别的其它 URL/设备; loop: -1 表示无限循环, 1 表示读一遍
        print("input source: ffmpeg demux")
        module = m.ModuleFFmpegDemux(source, -1 if args.loop else 1)
        if args.rtsp_transport == m.RTSP_STREAM_TYPE.RTSP_STREAM_TYPE_TCP:
            module.setFormatOption("rtsp_transport", "tcp", 0)
        elif (args.rtsp_transport
              == m.RTSP_STREAM_TYPE.RTSP_STREAM_TYPE_MULTICAST):
            module.setFormatOption("rtsp_transport", "udp_multicast", 0)
        else:
            module.setFormatOption("rtsp_transport", "udp", 0)
        # 减小探测数据量可以加快拉流启动
        module.setFormatOption("probesize", "200K", 0)

    configure_input_para(module, args)
    pipeline.video_source = pipeline.initialize(
        module, "input source", root=True)
    pipeline.raw_tail = pipeline.video_source
    return pipeline.video_source


def build_video_chain(pipeline, args):
    """视频处理链: 源(或解码) -> [缩放/格式转换/旋转]。"""
    source_para = pipeline.raw_tail.getOutputImagePara()
    output_width = args.output[0] if args.output else source_para.width
    output_height = args.output[1] if args.output else source_para.height

    # 1) 解码: 压缩码流交给 ModuleMppDec, RAW 输入直接进入下一步
    if m.v4l2fmtIsCompressed(source_para.v4l2Fmt) and not args.dec_disabled:
        decoder = m.ModuleMppDec()
        decoder.setBufferCount(10)  # 部分码流需要更多解码缓冲
        pipeline.raw_tail = pipeline.initialize(
            decoder, "MPP decoder", pipeline.raw_tail)

    # 2) 缩放/格式转换/旋转: 输出参数与解码结果不一致或要求旋转时插入处理模块
    decoded_para = pipeline.raw_tail.getOutputImagePara()
    need_process = False
    output_format = 0

    if not m.v4l2fmtIsCompressed(decoded_para.v4l2Fmt):
        if args.outputfmt:
            output_format = m.v4l2GetFmtByName(args.outputfmt)
            if output_format == 0:
                raise PipelineError(
                    "unsupported output format: {}".format(args.outputfmt))
        else:
            output_format = decoded_para.v4l2Fmt
        need_process = (
            decoded_para.width != output_width
            or decoded_para.height != output_height
            or decoded_para.v4l2Fmt != output_format
            or args.rotate != m.RgaRotate.RGA_ROTATE_NONE)

        # 旋转 90/270 时输出宽高对调
        if args.rotate in (m.RgaRotate.RGA_ROTATE_90,
                           m.RgaRotate.RGA_ROTATE_270):
            output_width, output_height = output_height, output_width

    if not need_process:
        return

    # stride 按最终宽高计算: --gl 的输出缓冲要以 DMA-BUF 导入 EGL, 部分 GPU
    # 用户态驱动(如 Mali)要求 pitch(hstride) 64 字节对齐; 其余路径 16 对齐。
    output_para = m.ImagePara(
        output_width, output_height,
        align(output_width, 64 if args.gl else 16),
        align(output_height, 16), output_format)

    if args.gl:
        # ModuleImageProcessor: EGL/GLES 图像处理, 变换走参数系统
        processor = m.ModuleImageProcessor(output_para)
        pipeline.modules.append(processor)
        degrees, mirror, flip = gpu_rotation(args.rotate)
        check(processor.setParameter(
                  "transform",
                  {"rotation": degrees, "mirror": mirror, "flip": flip}),
              "GPU image processor transform")
        check(processor.connectProducer(pipeline.raw_tail),
              "GPU image processor connect")
        check(processor.init(), "GPU image processor init")
        pipeline.raw_tail = processor
    else:
        # ModuleRga: 2D 硬件加速的格式转换/缩放/旋转
        processor = m.ModuleRga(output_para, args.rotate)
        processor.setBufferCount(2)
        pipeline.raw_tail = pipeline.initialize(
            processor, "RGA image processor", pipeline.raw_tail)


def build_audio_capture(pipeline, args):
    """--arecord: ALSA 采集 PCM -> ModuleAacEnc 编码, 供封装/推流输出。"""
    if not args.arecord:
        return
    sample_info = m.SampleInfo()
    sample_info.channels = 2
    sample_info.fmt = m.SAMPLE_FMT_S16
    sample_info.nb_samples = 1024
    sample_info.sample_rate = 48000

    pipeline.audio_source = pipeline.initialize(
        m.ModuleAlsaCapture(args.arecord, sample_info), "ALSA capture",
        root=True)
    pipeline.audio_tail = pipeline.initialize(
        m.ModuleAacEnc(sample_info), "AAC encoder", pipeline.audio_source)


def attach_audio_playback(pipeline, args):
    """--aplay: 有本地采集时回放采集的 AAC, 否则解码输入源中的音频。"""
    if not args.aplay:
        return
    audio_producer = pipeline.audio_tail or pipeline.video_source
    aac_decoder = pipeline.initialize(
        m.ModuleAacDec(), "AAC decoder", audio_producer)
    playback = m.ModuleAlsaPlayBack(args.aplay)
    playback.setSynchronize(pipeline.sync)
    pipeline.initialize(playback, "ALSA playback", aac_decoder)


def connect_audio_output(pipeline, args, sink, video_tail, label):
    """把音频(采集的 AAC 或输入源音频)接到支持音频的输出模块上。

    video_tail 是已连接的视频生产者; 与之相同时说明该连接已选中源的全部
    通道, 无需重复连接。
    """
    if not args.audio:
        return
    audio = pipeline.audio_tail or pipeline.video_source
    if audio is video_tail:
        return
    check(sink.connectProducer(audio), "{} audio connect".format(label))


def connect_sink(pipeline, sink, label, tail, args):
    """输出分支的公共流程: 视频连接 + 音频 + 同步时钟 + 初始化。"""
    pipeline.modules.append(sink)
    check(sink.connectProducer(tail), "{} video connect".format(label))
    connect_audio_output(pipeline, args, sink, tail, label)
    sink.setSynchronize(pipeline.sync)
    check(sink.init(), "{} init".format(label))
    return sink


def attach_source_dump(pipeline, args):
    """-f: 通过外部消费者把输入源的原始输出数据 dump 到文件。"""
    if not args.save_file:
        return
    dump_file = pipeline.add_file(open(args.save_file, "wb"))
    pipeline.video_source.addExternalConsumer(
        "source-dump", partial(file_callback, dump_file))


def build_instance(pipeline, args):
    """构建单个实例: 输入源 -> 视频处理链 -> 音频采集/dump 分支。"""
    # -s: 创建管线共用的同步时钟, 供显示/回放/封装/推流模块使用
    if args.sync != -1:
        pipeline.sync = m.Synchronize(m.SynchronizeType(args.sync))
        pipeline.sync.setFirstFrameDuration(50000)

    create_video_source(pipeline, args)
    build_video_chain(pipeline, args)
    build_audio_capture(pipeline, args)
    attach_source_dump(pipeline, args)


# ---------------------------------------------------------------------------
# 3. 输出分支
# ---------------------------------------------------------------------------

def attach_drm_display(pipeline, args, raw_tail, index, count):
    """-d: DRM 显示。多实例时按网格把屏幕分格, 每个实例占一个格子。"""
    if args.drmdisplay == -1:
        return
    display = m.ModuleDrmDisplay()
    display.setPlanePara(
        m.v4l2GetFmtByName("NV12"), args.drmdisplay,
        m.PLANE_TYPE.PLANE_TYPE_OVERLAY_OR_PRIMARY, args.zpos, 1,
        args.connector)
    display.setBufferCount(1)
    check(display.connectProducer(raw_tail), "DRM display connect")
    display.setSynchronize(pipeline.sync)
    check(display.init(), "DRM display init")
    pipeline.modules.append(display)

    cols, rows = grid_layout(count)
    plane_width = display.getDisplayPlaneW()
    plane_height = display.getDisplayPlaneH()
    input_para = display.getInputImagePara()
    cell_width = plane_width // max(cols, 1)
    cell_height = plane_height // max(rows, 1)
    width = min(cell_width, input_para.width)
    height = min(cell_height, input_para.height)
    x = (cell_width - width) // 2 + (index % cols) * cell_width
    y = (cell_height - height) // 2 + (index // cols) * cell_height
    display.setWindowRect(x, y, width, height)
    print("drm window {}: ({}, {}) {}x{}".format(index, x, y, width, height))


def attach_window_display(pipeline, args, raw_tail):
    """-x: 窗口(OpenGL)显示。"""
    if not args.x11display:
        return
    renderer = m.ModuleRendererVideo("FFMedia pipeline")
    check(renderer.connectProducer(raw_tail), "window display connect")
    renderer.setSynchronize(pipeline.sync)
    check(renderer.init(), "window display init")
    pipeline.modules.append(renderer)


def attach_cv_display(pipeline, args, raw_tail):
    """-c: OpenCV 窗口显示(Python 版独有, 演示外部消费者取帧)。"""
    if args.cvdisplay <= 0:
        return
    if cv2 is None or np is None:
        raise PipelineError("OpenCV/NumPy are required for --cvdisplay")
    if raw_tail.getOutputImagePara().v4l2Fmt != m.v4l2GetFmtByName("BGR24"):
        raise PipelineError("--cvdisplay requires -b BGR24")
    display = Cv2Display("FFMedia OpenCV ", pipeline.sync, args.cvdisplay)
    raw_tail.addExternalConsumer(
        "opencv-display", partial(cv2_callback, display))


def attach_encoder(pipeline, args, raw_tail):
    """-e: MPP 编码。返回编码后的流末端; 未启用编码时返回 raw_tail 本身,
    使文件/推流等输出可以直接转发 RAW 或压缩数据。"""
    if args.encodetype is None:
        return raw_tail
    encoder = m.ModuleMppEnc(args.encodetype)
    encoder.setBufferCount(8)
    encoder.setInputCachePoolSize(0)
    encoder.setDuration(0)  # 0 表示沿用输入时间戳
    return pipeline.initialize(encoder, "MPP encoder", raw_tail)


def attach_file_output(pipeline, args, tail):
    """-m: 写文件。默认 ModuleFileWriter; --use-ffmpeg-mux 时用
    ModuleFFmpegMux(支持 mp4/mkv/flv/ts 等封装及网络协议输出)。"""
    if not args.enmux:
        return
    if args.use_ffmpeg_mux is not None:
        muxer = m.ModuleFFmpegMux(args.enmux, args.use_ffmpeg_mux)
        connect_sink(pipeline, muxer, "FFmpeg muxer", tail, args)
    else:
        writer = m.ModuleFileWriter(args.enmux)
        connect_sink(pipeline, writer, "file writer", tail, args)


def attach_recorder(pipeline, args, tail):
    """--record: ModuleRecorder 分片录像, 按时间分片并可保留最近 N 个分片。"""
    if not args.record:
        return
    recorder = m.ModuleRecorder(args.record)
    pipeline.modules.append(recorder)
    check(recorder.connectProducer(tail), "recorder video connect")
    connect_audio_output(pipeline, args, recorder, tail, "recorder")
    if args.record_segtime > 0:
        check(recorder.setSegmentLimit(
                  args.record_segtime, m.ModuleRecorder.SEGMENT_DURATION_MS),
              "recorder segment limit")
    if args.record_keep > 0:
        check(recorder.setRetainedSegments(args.record_keep),
              "recorder retained segments")
    check(recorder.init(), "recorder init")
    print("record segments to: {}".format(args.record))


def attach_push_server(pipeline, args, tail, index):
    """-p: 内置推流服务, 默认 RTSP, --push-type rtmp 切换 RTMP。"""
    if not args.port:
        return
    path = args.push_path or "/live/{}".format(index)
    if args.push_type:
        server = m.ModuleRtmpServer(path, args.port)
        server.setBufferCount(0)
        connect_sink(pipeline, server, "RTMP server", tail, args)
    else:
        server = m.ModuleRtspServer(path, args.port)
        connect_sink(pipeline, server, "RTSP server", tail, args)
    print("start push stream: {}://<local ip>:{}{}".format(
        "rtmp" if args.push_type else "rtsp", args.port, path))


def attach_rtmp_publish(pipeline, args, tail):
    """--rtmp-url: ModuleRtmpClient 以推流模式连接已有 RTMP 服务。"""
    if not args.rtmp_url:
        return
    publisher = m.ModuleRtmpClient(args.rtmp_url, m.ImagePara(), 0)
    connect_sink(pipeline, publisher, "RTMP publisher", tail, args)
    print("rtmp client push to: {}".format(args.rtmp_url))


def attach_gb28181(pipeline, args, tail):
    """--gb28181-user-id 等: GB28181 客户端注册并向服务器推流。

    参数完整性在 get_parameters() 解析阶段校验, 此处可直接构建。
    """
    if not args.gb28181_user_id:
        return
    gb28181 = m.ModuleGB28181Client(args.gb28181_user_id, "ffmedia")
    connect_sink(pipeline, gb28181, "GB28181 client", tail, args)
    gb28181.setServerConfig(
        args.gb28181_server_id, args.gb28181_server_realm,
        args.gb28181_server_ip, args.gb28181_server_port, 3600)


def attach_outputs(pipeline, args, raw_tail, index, display_count):
    """挂接一个实例的全部输出分支:
    显示与音频回放接 RAW 数据, 其余输出接编码结果(未编码时为 RAW 本身)。"""
    # 1) 显示
    attach_drm_display(pipeline, args, raw_tail, index, display_count)
    attach_window_display(pipeline, args, raw_tail)
    attach_cv_display(pipeline, args, raw_tail)

    # 2) 音频回放
    attach_audio_playback(pipeline, args)

    # 3) 编码: 其余输出分支挂到编码结果之后
    tail = attach_encoder(pipeline, args, raw_tail)

    # 4) 文件 / 分片录像
    attach_file_output(pipeline, args, tail)
    attach_recorder(pipeline, args, tail)

    # 5) 推流服务 / RTMP 推流 / GB28181
    attach_push_server(pipeline, args, tail, index)
    attach_rtmp_publish(pipeline, args, tail)
    attach_gb28181(pipeline, args, tail)


# ---------------------------------------------------------------------------
# 4. OpenCV 显示与源 dump 回调
# ---------------------------------------------------------------------------

class Cv2Display:
    def __init__(self, name, sync, count):
        self.name = name
        self.sync = sync
        self.count = count


def cv2_callback(display, name, queue_size, media_buffer):
    del name, queue_size
    video_buffer = m.VideoBuffer.from_base(media_buffer)
    if display.sync is not None:
        delay = display.sync.updateVideo(video_buffer.getPUstimestamp(), 0)
        if delay > 0:
            time.sleep(delay / 1000000.0)

    para = video_buffer.getImagePara()
    image = np.ndarray(
        shape=(para.height, para.width, 3),
        buffer=video_buffer.getActiveData(),
        dtype=np.uint8,
        strides=(para.hstride * 3, 3, 1))
    for index in range(display.count):
        cv2.imshow(display.name + str(index), image)
    cv2.waitKey(1)


def file_callback(file_obj, name, queue_size, media_buffer):
    del name, queue_size
    file_obj.write(media_buffer.getActiveData())


# ---------------------------------------------------------------------------
# 6. main
# ---------------------------------------------------------------------------

def main():
    args = get_parameters()
    # 回放和采集是显式请求构建音频分支
    if args.aplay or args.arecord:
        args.audio = True

    count = max(1, args.count)
    stop_event = threading.Event()

    def request_stop(signum, frame):
        del signum, frame
        stop_event.set()

    signal.signal(signal.SIGINT, request_stop)
    signal.signal(signal.SIGTERM, request_stop)

    print("\n==================== demo.py ====================")
    pipelines = [Pipeline(stop_event) for _ in range(count)]
    failed = False

    try:
        # 1) 每个实例: 输入源 -> 解码 -> 缩放/转换 -> 音频采集/dump
        for index in range(count):
            build_instance(pipelines[index], instance_args(args, index, count))

        # 2) 输出分支: 每个实例各挂一套
        for index in range(count):
            attach_outputs(pipelines[index],
                           instance_args(args, index, count),
                           pipelines[index].raw_tail, index, count)

        # 未启用任何输出分支时给出体验提示
        if (args.drmdisplay == -1 and not args.x11display
                and args.cvdisplay <= 0
                and not args.enmux and not args.record and not args.port
                and not args.rtmp_url and not args.gb28181_user_id
                and not args.save_file):
            print("note: no output branch is enabled, nothing visible "
                  "will happen.\n"
                  "      try 'python3 demo.py {} -d 0' to display, or\n"
                  "          'python3 demo.py {} -e h264 -m out.mp4' to "
                  "transcode and save.".format(args.input_source,
                                               args.input_source))

        # 3) 启动: start() 会递归启动下游模块
        for pipeline in pipelines:
            pipeline.start()

        # 4) 等待结束: 本地文件 EOS 自动退出, 网络流用 Ctrl+C 停止
        if args.duration > 0:
            stop_event.wait(args.duration)
        else:
            while not stop_event.wait(1.0):
                pass
        # 让下游消费完最后的缓冲
        time.sleep(0.5)
    except (OSError, PipelineError, RuntimeError, ValueError) as error:
        print("FFMedia demo failed: {}".format(error))
        failed = True
    finally:
        # 5) 停止: 所有实例的输入源并发停止
        stop_pipelines(pipelines)
        if cv2 is not None:
            cv2.destroyAllWindows()

    return 1 if failed or any(p.failed for p in pipelines) else 0


if __name__ == "__main__":
    raise SystemExit(main())
