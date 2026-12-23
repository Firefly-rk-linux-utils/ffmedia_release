/*
 * FFMedia 通用管线示例。
 *
 * 本示例按命令行动态组合 FFMedia 模块, 展示各模块的标准用法:
 *
 *   输入(vi):   ModuleCam / ModuleFileReader / ModuleRtspClient /
 *               ModuleRtmpClient(拉流) / ModuleFFmpegDemux / ModuleAlsaCapture
 *   处理(vp):   ModuleMppDec / ModuleRga 或 ModuleImageProcessor(--gl) /
 *               ModuleMppEnc / ModuleAacDec / ModuleAacEnc
 *   输出(vo):   ModuleDrmDisplay / ModuleRendererVideo / ModuleFileWriter /
 *               ModuleFFmpegMux / ModuleRecorder(--record) /
 *               ModuleRtspServer / ModuleRtmpServer / ModuleRtmpClient(推流) /
 *               ModuleGB28181Client / ModuleAlsaPlayBack
 *
 * 典型管线:
 *
 *   输入源 -> [ModuleMppDec] -> [ModuleRga / ModuleImageProcessor]
 *         +-> [ModuleDrmDisplay / ModuleRendererVideo]          (RAW 显示)
 *         -> [ModuleMppEnc] -> 文件 / FFmpeg封装 / 分片录像 /
 *                             RTSP / RTMP 服务 / RTMP 推流 / GB28181
 *
 *   ALSA 采集 -> ModuleAacEnc ----------------------------------^ (音频)
 *   输入源音频 -> ModuleAacDec -> ModuleAlsaPlayBack               (音频回放)
 *
 * -c N 会创建 N 套独立管线并分格显示。
 *
 * Usage: ./demo <input source> [options]
 */

#include <getopt.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cmath>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "utils.hpp"

#include "base/ff_log.h"
#include "module/base_config.h"
#include "module/module_media.hpp"

#include "module/vi/module_cam.hpp"
#include "module/vi/module_fileReader.hpp"
#include "module/vi/module_rtspClient.hpp"
#include "module/vi/module_rtmpClient.hpp"
#include "module/vp/module_mppdec.hpp"
#include "module/vp/module_mppenc.hpp"
#include "module/vp/module_rga.hpp"
#include "module/vo/module_drmDisplay.hpp"
#include "module/vo/module_fileWriter.hpp"
#include "module/vo/module_gb28181Client.hpp"
#include "module/vo/module_rtmpServer.hpp"
#include "module/vo/module_rtspServer.hpp"

#if OPENGL_SUPPORT
#include "module/vp/module_imageProcessor.hpp"
#include "module/vo/module_rendererVideo.hpp"
#endif

#if AUDIO_SUPPORT
#include "module/vi/module_alsaCapture.hpp"
#include "module/vp/module_aacdec.hpp"
#include "module/vp/module_aacenc.hpp"
#include "module/vo/module_alsaPlayBack.hpp"
#endif

#if FFMPEG_SUPPORT
#include "module/vi/module_ffmpegDemux.hpp"
#include "module/vo/module_ffmpegMux.hpp"
#include "module/vo/module_recorder.hpp"
#endif

using namespace std;
using namespace FFMedia;

/* =========================================================================
 * 1. 命令行配置
 * ========================================================================= */

/* 无短选项形式的选项统一使用这里分配的值, 每个 case 无需再借助
 * getopt 内部状态区分同名选项。 */
enum LongOption {
    OPT_HELP = 1000,
    OPT_CONNECTOR,
    OPT_PORT,
    OPT_PUSH_TYPE,
    OPT_PUSH_PATH,
    OPT_RTMP_URL,
    OPT_RTSP_TRANSPORT,
    OPT_AUDIO,
    OPT_APLAY,
    OPT_ARECORD,
    OPT_DEC_DISABLED,
    OPT_GL,
    OPT_DURATION,
    OPT_RECORD,
    OPT_RECORD_SEGTIME,
    OPT_RECORD_KEEP,
    OPT_USE_FFMPEG_DEMUX,
    OPT_USE_FFMPEG_MUX,
    OPT_GB28181_USER_ID,
    OPT_GB28181_SERVER_ID,
    OPT_GB28181_SERVER_IP,
    OPT_GB28181_SERVER_PORT,
    OPT_GB28181_SERVER_REALM,
    OPT_GB28181_USERNAME,
    OPT_GB28181_PASSWORD,
};

struct DemoConfig {
    /* 输入 */
    string input_source;
    ImagePara input_para;               /* -i/-a: 输入尺寸和格式 */
    ImagePara output_para;              /* -o/-b: 处理后尺寸和格式 */
    bool loop = false;                  /* -l: 循环读取文件 */
    int instance_count = 1;             /* -c: 实例数量 */
    bool dec_enabled = true;            /* --dec_disabled: 跳过解码(转封装) */
    RgaRotate rotate = RGA_ROTATE_NONE; /* -r: 旋转/镜像 */
    int duration_sec = 0;               /* --duration: 运行秒数, 0 表示不限 */

    /* 处理 */
    bool use_gpu = false; /* --gl: 用 ModuleImageProcessor 代替 RGA */

    /* 显示 */
    bool drm_display = false;    /* -d: DRM 显示 */
    int drm_plane_id = 0;
    int drm_conn_id = 0;         /* --connector */
    int drm_zpos = 0xFF;         /* -z */
    bool window_display = false; /* -x: 窗口(OpenGL)显示 */

    /* 编码与文件输出 */
    bool enc_enabled = false;  /* -e: MPP 编码 */
    EncodeType encode_type = ENCODE_TYPE_H264;
    string output_filename;    /* -m: 输出文件 */
#if FFMPEG_SUPPORT
    bool ffmpeg_demux = false; /* --use_ffmpeg_demux */
    bool ffmpeg_mux = false;   /* --use_ffmpeg_mux */
    string ffmpeg_in_format;
    string ffmpeg_out_format;
    string record_pattern;          /* --record: 分片录像路径模式 */
    uint64_t record_segtime_ms = 0; /* --record_segtime */
    uint32_t record_keep = 0;       /* --record_keep */
#endif

    /* 推流 */
    bool push_enabled = false; /* --port: 内置推流服务 */
    int push_port = 0;
    bool push_rtmp = false;    /* --push_type rtmp */
    string push_path;          /* --push_path */
    string rtmp_url;           /* --rtmp_url: 推送到已有 RTMP 服务 */

    /* 网络输入 */
    RTSP_STREAM_TYPE rtsp_transport = RTSP_STREAM_TYPE_UDP;

    /* 音频与同步 */
    bool audio_enabled = false; /* --audio/--aplay/--arecord */
    string aplay_device;        /* --aplay */
    string arecord_device;      /* --arecord */
    int sync_mode = 0;          /* -s: 1=视频 2=音频 3=绝对时钟 */

    /* 其它 */
    string dump_filename;        /* -f: dump 输入源原始数据 */
    bool gb28181_enabled = false;
    string gb28181_user_id;      /* --gb28181_user_id */
    string gb28181_server_id;    /* --gb28181_server_id */
    string gb28181_server_ip;    /* --gb28181_server_ip */
    string gb28181_server_realm; /* --gb28181_server_realm, 默认取 server id */
    string gb28181_username;     /* --gb28181_username, Digest 鉴权用户名 */
    string gb28181_password;     /* --gb28181_password, Digest 鉴权密码 */
    int gb28181_server_port = 5060;
};

static void usage(const char* prog)
{
    ff_info(
        "Usage: %s <Input source> [Options]\n"
        "       %s [Options] --help\n\n"
        "Input source:\n"
        "    Camera device, media file, raw stream file, rtsp:// or rtmp:// url,\n"
        "    or any url that ffmpeg can open.\n\n"
        "Examples:\n"
        "    # decode a file and show it on the drm plane\n"
        "    %s input.mp4 -d 0\n\n"
        "    # transcode to h264 and save as mp4\n"
        "    %s input.mp4 -e h264 -m out.mp4\n\n"
        "    # camera preview\n"
        "    %s /dev/video0 -i 1920x1080 -a NV12 -d 0\n\n"
        "    # pull an rtsp stream over tcp and display with video clock\n"
        "    %s rtsp://host/path --rtsp_transport tcp -d 0 --sync=video\n\n"
        "    # segmented recording, 10s per segment, keep 6 segments\n"
        "    %s rtsp://host/path -e h264 --record clip_%%04u.mp4 \\\n"
        "        --record_segtime 10000 --record_keep 6\n"
        "\n"
        "Input and processing options:\n"
        "-i, --input WxH              Input image size. e.g. -i 1920x1080\n"
        "-a, --inputfmt FORMAT        Input pixel/compressed format, default auto\n"
        "-o, --output WxH             Output image size, default same as input\n"
        "-b, --outputfmt FORMAT       Output image format, default same as input\n"
        "-r, --rotate VALUE           Rotate or mirror. 0: none, 1: vflip,\n"
        "                              2: hflip, 90/180/270: rotate degree\n"
        "    --dec_disabled           Skip decode, forward compressed stream\n"
        "-l, --loop                   Loop reading the media file\n"
        "-c, --count N                Create N pipeline instances\n"
#if OPENGL_SUPPORT
        "    --gl                     Use ModuleImageProcessor (EGL/GLES) instead\n"
        "                              of RGA for scale/format/rotate\n"
#endif
        "    --duration N             Auto stop after N seconds, 0 waits for\n"
        "                              EOS or Ctrl+C. handy for quick trials\n"
        "\n"
        "Display options:\n"
        "-d, --drmdisplay PLANE_ID    DRM display, 0 to auto find plane\n"
        "    --connector CONN_ID      DRM connector, 0 to auto find\n"
        "-z, --zpos ZPOS              DRM plane zpos, default auto select\n"
        "-x, --x11                    Window display with OpenGL render\n"
        "\n"
        "Encode, save and push options:\n"
        "-e, --encodetype TYPE        MPP encode: h264, h265 or mjpeg\n"
        "-m, --enmux URI              Write the pipeline tail to a file or uri,\n"
        "                              muxer type depends on the suffix.\n"
        "                              e.g. -m out.mp4 | -m out.h264\n"
        "    --port PORT              Start inner rtsp/rtmp server on the port\n"
        "    --push_type rtsp|rtmp    Inner server type, default rtsp\n"
        "    --push_path PATH         Inner server path, default /live/N\n"
        "    --rtmp_url URL           Push to an existing rtmp server\n"
#if FFMPEG_SUPPORT
        "    --use_ffmpeg_demux[FMT]  Force ModuleFFmpegDemux on input.\n"
        "                              e.g. --use_ffmpeg_demux=rtsp\n"
        "    --use_ffmpeg_mux[FMT]    Use ModuleFFmpegMux for -m output.\n"
        "                              e.g. --use_ffmpeg_mux=rtsp\n"
        "    --record PATTERN         Segmented recording with ModuleRecorder.\n"
        "                              e.g. --record clip_%%04u.mp4\n"
        "    --record_segtime MS      Segment duration in milliseconds\n"
        "    --record_keep N          Retained segment count, 0 keeps all\n"
#endif
        "\n"
        "Audio and sync options:\n"
        "    --audio                  Request audio from input or inner server\n"
        "    --aplay DEVICE           Decode audio and play with ALSA\n"
        "    --arecord DEVICE         Capture ALSA audio and encode AAC\n"
        "-s, --sync[=video|abs]      Enable synchronize, default audio clock.\n"
        "                              The value must follow '=' (getopt rule)\n"
        "\n"
        "Network and misc options:\n"
        "    --rtsp_transport udp|tcp|multicast\n"
        "    --gb28181_user_id ID     Enable GB28181 client, set local user id\n"
        "    --gb28181_server_id ID  GB28181 server id (default realm)\n"
        "    --gb28181_server_ip IP  GB28181 server ip\n"
        "    --gb28181_server_port PORT\n"
        "    --gb28181_server_realm REALM\n"
        "                              SIP Digest realm, defaults to server id\n"
        "    --gb28181_username NAME  SIP Digest authentication username\n"
        "    --gb28181_password PASS  SIP Digest authentication password\n"
        "-f, --file PATH              Dump the source output data to file\n"
        "-h, --help                   Show this help and exit\n"
        "\n",
        prog, prog, prog, prog, prog, prog, prog);
}

static const char* short_options = "i:o:a:b:c:d:z:e:f:m:r:s::xl";

/* clang-format off */
static struct option long_options[] = {
    {"help",              no_argument,       NULL, OPT_HELP},
    {"input",             required_argument, NULL, 'i'},
    {"output",            required_argument, NULL, 'o'},
    {"inputfmt",          required_argument, NULL, 'a'},
    {"outputfmt",         required_argument, NULL, 'b'},
    {"count",             required_argument, NULL, 'c'},
    {"drmdisplay",        required_argument, NULL, 'd'},
    {"connector",         required_argument, NULL, OPT_CONNECTOR},
    {"zpos",              required_argument, NULL, 'z'},
    {"encodetype",        required_argument, NULL, 'e'},
    {"file",              required_argument, NULL, 'f'},
    {"enmux",             required_argument, NULL, 'm'},
    {"rotate",            required_argument, NULL, 'r'},
    {"sync",              optional_argument, NULL, 's'},
    {"loop",              no_argument,       NULL, 'l'},
    {"x11",               no_argument,       NULL, 'x'},
    {"duration",          required_argument, NULL, OPT_DURATION},
    {"port",              required_argument, NULL, OPT_PORT},
    {"push_type",         required_argument, NULL, OPT_PUSH_TYPE},
    {"push_path",         required_argument, NULL, OPT_PUSH_PATH},
    {"rtmp_url",          required_argument, NULL, OPT_RTMP_URL},
    {"rtsp_transport",    required_argument, NULL, OPT_RTSP_TRANSPORT},
    {"audio",             no_argument,       NULL, OPT_AUDIO},
    {"aplay",             required_argument, NULL, OPT_APLAY},
    {"arecord",           required_argument, NULL, OPT_ARECORD},
    {"dec_disabled",      no_argument,       NULL, OPT_DEC_DISABLED},
    {"gl",                no_argument,       NULL, OPT_GL},
#if FFMPEG_SUPPORT
    {"use_ffmpeg_demux",  optional_argument, NULL, OPT_USE_FFMPEG_DEMUX},
    {"use_ffmpeg_mux",    optional_argument, NULL, OPT_USE_FFMPEG_MUX},
    {"record",            required_argument, NULL, OPT_RECORD},
    {"record_segtime",    required_argument, NULL, OPT_RECORD_SEGTIME},
    {"record_keep",       required_argument, NULL, OPT_RECORD_KEEP},
#endif
    {"gb28181_user_id",     required_argument, NULL, OPT_GB28181_USER_ID},
    {"gb28181_server_id",   required_argument, NULL, OPT_GB28181_SERVER_ID},
    {"gb28181_server_ip",   required_argument, NULL, OPT_GB28181_SERVER_IP},
    {"gb28181_server_port", required_argument, NULL, OPT_GB28181_SERVER_PORT},
    {"gb28181_server_realm", required_argument, NULL, OPT_GB28181_SERVER_REALM},
    {"gb28181_username",    required_argument, NULL, OPT_GB28181_USERNAME},
    {"gb28181_password",    required_argument, NULL, OPT_GB28181_PASSWORD},
    {NULL, 0, NULL, 0}
};
/* clang-format on */

/* 统一的错误输出: 模块连接/初始化失败时返回负 errno, 这里打印后向上传递。 */
static int fail(const char* what, int ret)
{
    ff_error("%s failed: %d\n", what, ret);
    return ret < 0 ? ret : -1;
}

/* 解析 "WxH" 形式的尺寸参数。 */
static int parseSizeValue(const char* str, uint32_t& width, uint32_t& height)
{
    if (strstr(str, "x") == NULL) {
        ff_error("size must be like 640x480\n");
        return -1;
    }
    width = atoi(str);
    height = atoi(strstr(str, "x") + 1);
    if (width == 0 || height == 0) {
        ff_error("invalid size: %s\n", str);
        return -1;
    }
    return 0;
}

static int parseSize(const char* str, ImagePara& para)
{
    int ret = parseSizeValue(str, para.width, para.height);
    if (ret == 0) {
        para.hstride = para.width;
        para.vstride = para.height;
    }
    return ret;
}

static int parseFormat(const char* str, ImagePara& para)
{
    uint32_t format = v4l2GetFmtByName(str);
    if (format == 0) {
        ff_error("format %s is not supported\n", str);
        return -1;
    }
    para.v4l2Fmt = format;
    return 0;
}

static int parseEncodeType(const char* str, EncodeType& type)
{
    if (strstr(str, "264") != NULL)
        type = ENCODE_TYPE_H264;
    else if (strstr(str, "265") != NULL)
        type = ENCODE_TYPE_H265;
    else if (strstr(str, "jpeg") != NULL)
        type = ENCODE_TYPE_MJPEG;
    else {
        ff_error("encode type %s is not supported\n", str);
        return -1;
    }
    return 0;
}

static int parseRotate(const char* str, RgaRotate& rotate)
{
    switch (atoi(str)) {
        case 0:
            rotate = RGA_ROTATE_NONE;
            return 0;
        case 1:
            rotate = RGA_ROTATE_VFLIP;
            return 0;
        case 2:
            rotate = RGA_ROTATE_HFLIP;
            return 0;
        case 90:
            rotate = RGA_ROTATE_90;
            return 0;
        case 180:
            rotate = RGA_ROTATE_180;
            return 0;
        case 270:
            rotate = RGA_ROTATE_270;
            return 0;
        default:
            ff_error("rotate(%s) is not supported\n", str);
            return -1;
    }
}

/* 多实例时为输出文件名追加实例序号: out.mp4 -> out_00.mp4 */
static string indexedFilename(const string& name, int index)
{
    if (name.empty())
        return name;
    char suffix[16];
    snprintf(suffix, sizeof(suffix), "_%02d", index);
    size_t dot = name.find_last_of('.');
    if (dot == string::npos || dot == 0)
        return name + suffix;
    return name.substr(0, dot) + suffix + name.substr(dot);
}

/* 按实例序号复制一份配置, 使每个实例的输出文件互不冲突。 */
static DemoConfig instanceConfig(const DemoConfig& config, int index, int count)
{
    DemoConfig instance = config;
    if (count > 1) {
        instance.dump_filename = indexedFilename(config.dump_filename, index);
        instance.output_filename = indexedFilename(config.output_filename, index);
#if FFMPEG_SUPPORT
        instance.record_pattern = indexedFilename(config.record_pattern, index);
#endif
    }
    return instance;
}

static int parseConfig(int argc, char** argv, DemoConfig& config)
{
    int c, option_index = 0;

    while ((c = getopt_long(argc, argv, short_options, long_options,
                            &option_index))
           != -1) {
        switch (c) {
            case OPT_HELP:
                usage(argv[0]);
                exit(0);
            case 'i':
                if (parseSize(optarg, config.input_para) != 0)
                    return -1;
                break;
            case 'o':
                if (parseSize(optarg, config.output_para) != 0)
                    return -1;
                break;
            case 'a':
                if (parseFormat(optarg, config.input_para) != 0)
                    return -1;
                break;
            case 'b':
                if (parseFormat(optarg, config.output_para) != 0)
                    return -1;
                break;
            case 'c':
                config.instance_count = atoi(optarg);
                break;
            case 'd':
                config.drm_plane_id = atoi(optarg);
                config.drm_display = true;
                break;
            case OPT_CONNECTOR:
                config.drm_conn_id = atoi(optarg);
                break;
            case 'z':
                config.drm_zpos = atoi(optarg);
                break;
            case 'e':
                if (parseEncodeType(optarg, config.encode_type) != 0)
                    return -1;
                config.enc_enabled = true;
                break;
            case 'f':
                config.dump_filename = optarg;
                break;
            case 'm':
                config.output_filename = optarg;
                break;
            case 'r':
                if (parseRotate(optarg, config.rotate) != 0)
                    return -1;
                break;
            case 'l':
                config.loop = true;
                break;
            case 'x':
                config.window_display = true;
                break;
            case 's':
                /* -s 默认音频时钟; --sync=video / --sync=abs 指定时钟 */
                if (optarg == NULL || strcmp(optarg, "audio") == 0)
                    config.sync_mode = 2;
                else if (strcmp(optarg, "video") == 0)
                    config.sync_mode = 1;
                else if (strcmp(optarg, "abs") == 0)
                    config.sync_mode = 3;
                else {
                    ff_error("unsupported sync mode: %s\n", optarg);
                    return -1;
                }
                break;
            case OPT_DURATION:
                config.duration_sec = atoi(optarg);
                if (config.duration_sec < 0) {
                    ff_error("--duration must be >= 0\n");
                    return -1;
                }
                break;
            case OPT_PORT:
                config.push_port = atoi(optarg);
                config.push_enabled = true;
                break;
            case OPT_PUSH_TYPE:
                config.push_rtmp = (strcmp(optarg, "rtmp") == 0);
                break;
            case OPT_PUSH_PATH:
                config.push_path = optarg;
                break;
            case OPT_RTMP_URL:
                config.rtmp_url = optarg;
                break;
            case OPT_RTSP_TRANSPORT:
                if (strcmp(optarg, "tcp") == 0)
                    config.rtsp_transport = RTSP_STREAM_TYPE_TCP;
                else if (strcmp(optarg, "multicast") == 0)
                    config.rtsp_transport = RTSP_STREAM_TYPE_MULTICAST;
                else
                    config.rtsp_transport = RTSP_STREAM_TYPE_UDP;
                break;
            case OPT_AUDIO:
            case OPT_APLAY:
            case OPT_ARECORD:
                /* 任一音频选项都开启音频分支 */
                config.audio_enabled = true;
                if (c == OPT_APLAY)
                    config.aplay_device = optarg;
                else if (c == OPT_ARECORD)
                    config.arecord_device = optarg;
                break;
            case OPT_DEC_DISABLED:
                config.dec_enabled = false;
                break;
            case OPT_GL:
#if OPENGL_SUPPORT
                config.use_gpu = true;
#else
                ff_error("--gl requires OpenGL support\n");
                return -1;
#endif
                break;
#if FFMPEG_SUPPORT
            case OPT_USE_FFMPEG_DEMUX:
                config.ffmpeg_demux = true;
                if (optarg)
                    config.ffmpeg_in_format = optarg;
                break;
            case OPT_USE_FFMPEG_MUX:
                config.ffmpeg_mux = true;
                if (optarg)
                    config.ffmpeg_out_format = optarg;
                break;
            case OPT_RECORD:
                config.record_pattern = optarg;
                break;
            case OPT_RECORD_SEGTIME:
                config.record_segtime_ms = strtoull(optarg, NULL, 0);
                break;
            case OPT_RECORD_KEEP:
                config.record_keep = strtoul(optarg, NULL, 0);
                break;
#endif
            case OPT_GB28181_USER_ID:
            case OPT_GB28181_SERVER_ID:
            case OPT_GB28181_SERVER_IP:
            case OPT_GB28181_SERVER_PORT:
            case OPT_GB28181_SERVER_REALM:
            case OPT_GB28181_USERNAME:
            case OPT_GB28181_PASSWORD:
                /* 任一 gb28181 选项都启用该分支 */
                config.gb28181_enabled = true;
                if (c == OPT_GB28181_USER_ID)
                    config.gb28181_user_id = optarg;
                else if (c == OPT_GB28181_SERVER_ID)
                    config.gb28181_server_id = optarg;
                else if (c == OPT_GB28181_SERVER_IP)
                    config.gb28181_server_ip = optarg;
                else if (c == OPT_GB28181_SERVER_REALM)
                    config.gb28181_server_realm = optarg;
                else if (c == OPT_GB28181_USERNAME)
                    config.gb28181_username = optarg;
                else if (c == OPT_GB28181_PASSWORD)
                    config.gb28181_password = optarg;
                else
                    config.gb28181_server_port = atoi(optarg);
                break;
            default:
                return -1;
        }
    }

    /* 第一个非选项参数为输入源 */
    if (optind < argc)
        config.input_source = argv[optind];
    if (config.input_source.empty()) {
        ff_error("input source is not set\n");
        return -1;
    }

    /* GB28181 需要完整的注册信息, 在此给出明确错误而不是留到模块深处 */
    if (config.gb28181_enabled
        && (config.gb28181_user_id.empty() || config.gb28181_server_id.empty()
            || config.gb28181_server_ip.empty())) {
        ff_error("GB28181 requires --gb28181_user_id, --gb28181_server_id "
                 "and --gb28181_server_ip\n");
        return -1;
    }

#if FFMPEG_SUPPORT
    if (config.record_pattern.empty()
        && (config.record_segtime_ms > 0 || config.record_keep > 0))
        ff_warn("--record_segtime/--record_keep take effect only with --record\n");
#endif
    return 0;
}

/* =========================================================================
 * 2. 单个实例的管线构建
 * ========================================================================= */

/* 一套独立的媒体管线。生产者持有消费者的强引用, 因此只需显式持有各源模块;
 * raw_tail/audio_tail 用于后续挂接输出分支。 */
struct Pipeline {
    shared_ptr<ModuleMedia> video_source; /* 视频输入源 */
    shared_ptr<ModuleMedia> audio_source; /* ALSA 采集源(--arecord) */
    shared_ptr<ModuleMedia> raw_tail;     /* RAW 视频链末端 */
    shared_ptr<ModuleMedia> audio_tail;   /* AAC 音频链末端(--arecord) */
    shared_ptr<Synchronize> sync;         /* 音视频同步时钟(-s) */
    FILE* dump_file = nullptr;            /* -f dump 文件 */
};

/* 计算把 count 个画面铺满一个矩形的网格布局。 */
static void gridLayout(int count, int& cols, int& rows)
{
    int side = (int)sqrt((double)count);
    if (side * side >= count) {
        cols = rows = side;
    } else if (side * (side + 1) >= count) {
        cols = side + 1;
        rows = side;
    } else {
        cols = rows = side + 1;
    }
}

/* 按输入类型选择源模块:
 *   rtsp:// -> ModuleRtspClient   rtmp:// -> ModuleRtmpClient(拉流)
 *   字符设备 -> ModuleCam          普通文件 -> ModuleFileReader
 *   其它(URL/设备) 或 --use_ffmpeg_demux -> ModuleFFmpegDemux */
static int createVideoSource(const DemoConfig& config, Pipeline& pl)
{
    int ret;
    const string& source = config.input_source;
    shared_ptr<ModuleMedia> module;

    bool force_ffmpeg =
#if FFMPEG_SUPPORT
        config.ffmpeg_demux;
#else
        false;
#endif

    if (!force_ffmpeg && source.compare(0, 4, "rtsp") == 0) {
        ff_info("input source: rtsp client\n");
        auto rtsp = make_shared<ModuleRtspClient>(source, config.rtsp_transport,
                                                  true, config.audio_enabled);
        rtsp->setBufferCount(20);
        module = rtsp;
    } else if (!force_ffmpeg && source.compare(0, 4, "rtmp") == 0) {
        ff_info("input source: rtmp client\n");
        auto rtmp = make_shared<ModuleRtmpClient>(source);
        rtmp->setBufferCount(20);
        module = rtmp;
    } else if (!force_ffmpeg) {
        struct stat st;
        if (stat(source.c_str(), &st) == 0 && S_ISCHR(st.st_mode)) {
            ff_info("input source: v4l2 camera\n");
            auto cam = make_shared<ModuleCam>(source);
            cam->setOutputImagePara(config.input_para);
            cam->setBufferCount(4);
            module = cam;
        } else if (stat(source.c_str(), &st) == 0 && S_ISREG(st.st_mode)) {
            ff_info("input source: file reader\n");
            auto reader = make_shared<ModuleFileReader>(source, config.loop);
            if (config.input_para.width > 0 || config.input_para.height > 0)
                reader->setOutputImagePara(config.input_para);
            reader->setBufferCount(20);
            module = reader;
        }
    }

    if (!module) {
#if FFMPEG_SUPPORT
        ff_info("input source: ffmpeg demux\n");
        /* loop: -1 表示无限循环, 1 表示读一遍 */
        auto demux = make_shared<ModuleFFmpegDemux>(source, config.loop ? -1 : 1);
        demux->setOutputImagePara(config.input_para);
        demux->setInputFormat(config.ffmpeg_in_format);
        if (config.rtsp_transport == RTSP_STREAM_TYPE_TCP)
            demux->setFormatOption("rtsp_transport", "tcp", 0);
        else if (config.rtsp_transport == RTSP_STREAM_TYPE_MULTICAST)
            demux->setFormatOption("rtsp_transport", "udp_multicast", 0);
        else
            demux->setFormatOption("rtsp_transport", "udp", 0);
        /* 减小探测数据量可以加快拉流启动 */
        demux->setFormatOption("probesize", "200K", 0);
        module = demux;
#else
        ff_error("unsupported input source: %s\n", source.c_str());
        return -1;
#endif
    }

    ret = module->init();
    if (ret < 0)
        return fail("source init", ret);

    pl.video_source = module;
    pl.raw_tail = module;
    return 0;
}

#if OPENGL_SUPPORT
/* 把 demo 的旋转参数映射为 ModuleImageProcessor 的 transform 参数。 */
static void gpuTransform(RgaRotate rotate, int64_t& rotation, bool& mirror,
                         bool& flip)
{
    switch (rotate) {
        case RGA_ROTATE_90:
            rotation = 90;
            break;
        case RGA_ROTATE_180:
            rotation = 180;
            break;
        case RGA_ROTATE_270:
            rotation = 270;
            break;
        case RGA_ROTATE_VFLIP:
            flip = true;
            break;
        case RGA_ROTATE_HFLIP:
            mirror = true;
            break;
        default:
            break;
    }
}
#endif

/* 视频处理链: 源(或解码) -> [缩放/格式转换/旋转]。
 * raw_tail 从源模块开始, 按需串接 ModuleMppDec 与 ModuleRga(或 --gl 的
 * ModuleImageProcessor)。 */
static int buildVideoChain(const DemoConfig& config, Pipeline& pl)
{
    int ret;
    const ImagePara source_para = pl.raw_tail->getOutputImagePara();

    /* 输出尺寸缺省跟随输入 */
    ImagePara output_para = config.output_para;
    if (output_para.width == 0)
        output_para.width = source_para.width;
    if (output_para.height == 0)
        output_para.height = source_para.height;

    /* 1) 解码: 压缩码流交给 ModuleMppDec, RAW 输入直接进入下一步 */
    if (config.dec_enabled && v4l2fmtIsCompressed(source_para.v4l2Fmt)) {
        auto dec = make_shared<ModuleMppDec>();
        ret = dec->connectProducer(pl.raw_tail);
        if (ret < 0)
            return fail("decoder connect", ret);
        /* 部分码流需要更多解码缓冲 */
        dec->setBufferCount(10);
        ret = dec->init();
        if (ret < 0)
            return fail("decoder init", ret);
        pl.raw_tail = dec;
    }

    /* 2) 缩放/格式转换/旋转: 输出参数与解码结果不一致或要求旋转时插入处理模块 */
    const ImagePara decoded_para = pl.raw_tail->getOutputImagePara();
    bool need_process = false;

    if (!v4l2fmtIsCompressed(decoded_para.v4l2Fmt)) {
        if (output_para.v4l2Fmt == 0)
            output_para.v4l2Fmt = decoded_para.v4l2Fmt;
        if (decoded_para.width != output_para.width
            || decoded_para.height != output_para.height
            || decoded_para.v4l2Fmt != output_para.v4l2Fmt)
            need_process = true;
        if (config.rotate != RGA_ROTATE_NONE)
            need_process = true;

        /* 旋转 90/270 时输出宽高对调 */
        if (config.rotate == RGA_ROTATE_90 || config.rotate == RGA_ROTATE_270)
            swap(output_para.width, output_para.height);
    }

    /* stride 按最终宽高计算: 虚宽 64 字节对齐，以满足不同硬件要求 */
    output_para.hstride = ALIGN(output_para.width, 64);
    output_para.vstride = ALIGN(output_para.height, 16);

    if (!need_process)
        return 0;

#if OPENGL_SUPPORT
    if (config.use_gpu) {
        /* ModuleImageProcessor: EGL/GLES 图像处理, 输出与变换走参数系统 */
        auto gpu = make_shared<ModuleImageProcessor>(output_para);
        int64_t rotation = 0;
        bool mirror = false, flip = false;
        gpuTransform(config.rotate, rotation, mirror, flip);
        ret = gpu->setParameter("transform",
                                ParameterObject({{"rotation", rotation},
                                                 {"mirror", mirror},
                                                 {"flip", flip}}));
        if (ret < 0)
            return fail("image processor transform", ret);
        ret = gpu->connectProducer(pl.raw_tail);
        if (ret < 0)
            return fail("image processor connect", ret);
        ret = gpu->init();
        if (ret < 0)
            return fail("image processor init", ret);
        pl.raw_tail = gpu;
        return 0;
    }
#endif

    /* ModuleRga: 2D 硬件加速的格式转换/缩放/旋转 */
    auto rga = make_shared<ModuleRga>(output_para, config.rotate);
    ret = rga->connectProducer(pl.raw_tail);
    if (ret < 0)
        return fail("rga connect", ret);
    rga->setBufferCount(2);
    ret = rga->init();
    if (ret < 0)
        return fail("rga init", ret);
    pl.raw_tail = rga;
    return 0;
}

#if AUDIO_SUPPORT
/* --arecord: ALSA 采集 PCM -> ModuleAacEnc 编码, 结果供封装/推流输出使用。 */
static int buildAudioCapture(const DemoConfig& config, Pipeline& pl)
{
    if (config.arecord_device.empty())
        return 0;

    SampleInfo info;
    info.channels = 2;
    info.fmt = SAMPLE_FMT_S16;
    info.nb_samples = 1024;
    info.sample_rate = 48000;

    auto capture = make_shared<ModuleAlsaCapture>(config.arecord_device, info);
    int ret = capture->init();
    if (ret < 0)
        return fail("alsa capture init", ret);

    auto aac_enc = make_shared<ModuleAacEnc>();
    ret = aac_enc->connectProducer(capture);
    if (ret < 0)
        return fail("aac encoder connect", ret);
    ret = aac_enc->init();
    if (ret < 0)
        return fail("aac encoder init", ret);

    pl.audio_source = capture;
    pl.audio_tail = aac_enc;
    return 0;
}

/* --aplay: 有本地采集时回放采集的 AAC, 否则解码输入源中的音频。 */
static int attachAudioPlayback(const DemoConfig& config, Pipeline& pl)
{
    if (config.aplay_device.empty())
        return 0;

    shared_ptr<ModuleMedia> audio_producer = pl.audio_tail ? pl.audio_tail : pl.video_source;

    auto aac_dec = make_shared<ModuleAacDec>();
    int ret = aac_dec->connectProducer(audio_producer);
    if (ret < 0)
        return fail("aac decoder connect", ret);
    ret = aac_dec->init();
    if (ret < 0)
        return fail("aac decoder init", ret);

    auto playback = make_shared<ModuleAlsaPlayBack>(config.aplay_device);
    ret = playback->connectProducer(aac_dec);
    if (ret < 0)
        return fail("alsa playback connect", ret);
    playback->setSynchronize(pl.sync);
    ret = playback->init();
    if (ret < 0)
        return fail("alsa playback init", ret);
    return 0;
}
#endif

/* 把音频(采集的 AAC 或输入源音频)接到支持音频的输出模块上。
 * video_tail 是已连接的视频生产者; 与之相同时说明该连接已选中源的全部通道。 */
static int connectAudioOutput(const DemoConfig& config, Pipeline& pl,
                              const shared_ptr<ModuleMedia>& sink,
                              const shared_ptr<ModuleMedia>& video_tail)
{
    if (!config.audio_enabled)
        return 0;

    shared_ptr<ModuleMedia> audio = pl.audio_tail ? pl.audio_tail : pl.video_source;
    if (audio == video_tail)
        return 0;

    int ret = sink->connectProducer(audio);
    if (ret < 0)
        return fail("audio connect", ret);
    return 0;
}

/* -f: 通过外部消费者把输入源的原始输出数据 dump 到文件。 */
static int attachSourceDump(const DemoConfig& config, Pipeline& pl)
{
    if (config.dump_filename.empty())
        return 0;

    pl.dump_file = fopen(config.dump_filename.c_str(), "wb");
    if (!pl.dump_file) {
        ff_error("open dump file failed: %s\n", config.dump_filename.c_str());
        return -errno;
    }

    FILE* fp = pl.dump_file;
    pl.video_source->addExternalConsumer(
        "source-dump",
        [fp](const string&, int, const shared_ptr<MediaBuffer>& buffer) {
            if (!buffer)
                return;
            auto video = dynamic_pointer_cast<VideoBuffer>(buffer);
            if (buffer->getMediaBufferType() != BUFFER_TYPE_VIDEO
                || v4l2fmtIsCompressed(video->getImagePara().v4l2Fmt))
                dump_normalbuffer_to_file(video, fp);
            else
                dump_videobuffer_to_file(video, fp);
        });
    return 0;
}

/* 构建单个实例: 输入源 -> 视频处理链 -> 音频采集/dump 分支。 */
static int buildPipeline(const DemoConfig& config, Pipeline& pl)
{
    /* -s: 创建管线共用的同步时钟, 供显示/回放/封装/推流模块使用 */
    if (config.sync_mode != 0) {
        pl.sync = make_shared<Synchronize>(SynchronizeType(config.sync_mode - 1));
        pl.sync->setFirstFrameDuration(50000);
    }

    int ret = createVideoSource(config, pl);
    if (ret < 0)
        return ret;

    ret = buildVideoChain(config, pl);
    if (ret < 0)
        return ret;

#if AUDIO_SUPPORT
    ret = buildAudioCapture(config, pl);
    if (ret < 0)
        return ret;
#endif

    return attachSourceDump(config, pl);
}

/* =========================================================================
 * 3. 输出分支
 * ========================================================================= */

/* -d: DRM 显示。多实例时按网格把屏幕分格, 每个实例占一个格子。 */
static int attachDrmDisplay(const DemoConfig& config, Pipeline& pl,
                            const shared_ptr<ModuleMedia>& raw_tail,
                            int index, int count)
{
    auto display = make_shared<ModuleDrmDisplay>();
    display->setPlanePara(V4L2_PIX_FMT_NV12, config.drm_plane_id,
                          PLANE_TYPE_OVERLAY_OR_PRIMARY, config.drm_zpos, 1,
                          config.drm_conn_id);
    display->setBufferCount(1);
    int ret = display->connectProducer(raw_tail);
    if (ret < 0)
        return fail("drm display connect", ret);
    display->setSynchronize(pl.sync);
    ret = display->init();
    if (ret < 0)
        return fail("drm display init", ret);

    int cols, rows;
    gridLayout(count, cols, rows);
    uint32_t plane_w = 0, plane_h = 0;
    display->getPlaneSize(&plane_w, &plane_h);
    const ImagePara input_para = display->getInputImagePara();
    const uint32_t cell_w = plane_w / max(cols, 1);
    const uint32_t cell_h = plane_h / max(rows, 1);
    const uint32_t w = min(cell_w, input_para.width);
    const uint32_t h = min(cell_h, input_para.height);
    const uint32_t x = (cell_w - w) / 2 + (index % cols) * cell_w;
    const uint32_t y = (cell_h - h) / 2 + (index / cols) * cell_h;

    display->setWindowRect(x, y, w, h);
    ff_info("drm window %d: (%u, %u) %ux%u\n", index, x, y, w, h);
    return 0;
}

#if OPENGL_SUPPORT
/* -x: 窗口(OpenGL)显示。 */
static int attachWindowDisplay(Pipeline& pl,
                               const shared_ptr<ModuleMedia>& raw_tail)
{
    auto display = make_shared<ModuleRendererVideo>();
    int ret = display->connectProducer(raw_tail);
    if (ret < 0)
        return fail("window display connect", ret);
    display->setSynchronize(pl.sync);
    ret = display->init();
    if (ret < 0)
        return fail("window display init", ret);
    return 0;
}
#endif

/* -e: MPP 编码。返回编码后的流末端; 未启用编码时返回 raw_tail 本身,
 * 使文件/推流等输出可以直接转发 RAW 或压缩数据。 */
static int attachEncoder(const DemoConfig& config,
                         const shared_ptr<ModuleMedia>& raw_tail,
                         shared_ptr<ModuleMedia>& encoded_tail)
{
    encoded_tail = raw_tail;
    if (!config.enc_enabled)
        return 0;

    auto enc = make_shared<ModuleMppEnc>(config.encode_type);
    int ret = enc->connectProducer(raw_tail);
    if (ret < 0)
        return fail("encoder connect", ret);
    enc->setBufferCount(8);
    enc->setInputCachePoolSize(0);
    enc->setDuration(0); /* 0 表示沿用输入时间戳 */
    ret = enc->init();
    if (ret < 0)
        return fail("encoder init", ret);
    encoded_tail = enc;
    return 0;
}

/* -m: 写文件。默认 ModuleFileWriter; --use_ffmpeg_mux 时用 ModuleFFmpegMux
 * (支持 mp4/mkv/flv/ts 等封装及网络协议输出)。 */
static int attachFileOutput(const DemoConfig& config, Pipeline& pl,
                            const shared_ptr<ModuleMedia>& tail)
{
    int ret;
#if FFMPEG_SUPPORT
    if (config.ffmpeg_mux) {
        auto muxer = make_shared<ModuleFFmpegMux>(config.output_filename,
                                                  config.ffmpeg_out_format);
        ret = muxer->connectProducer(tail);
        if (ret < 0)
            return fail("ffmpeg mux video connect", ret);
        ret = connectAudioOutput(config, pl, muxer, tail);
        if (ret < 0)
            return ret;
        muxer->setSynchronize(pl.sync);
        ret = muxer->init();
        if (ret < 0)
            return fail("ffmpeg mux init", ret);
        return 0;
    }
#endif

    auto writer = make_shared<ModuleFileWriter>(config.output_filename);
    ret = writer->connectProducer(tail);
    if (ret < 0)
        return fail("file writer video connect", ret);
    ret = connectAudioOutput(config, pl, writer, tail);
    if (ret < 0)
        return ret;
    ret = writer->init();
    if (ret < 0)
        return fail("file writer init", ret);
    return 0;
}

#if FFMPEG_SUPPORT
/* --record: ModuleRecorder 分片录像, 按时间分片并可保留最近 N 个分片。 */
static int attachRecorder(const DemoConfig& config, Pipeline& pl,
                          const shared_ptr<ModuleMedia>& tail)
{
    if (config.record_pattern.empty())
        return 0;

    auto recorder = make_shared<ModuleRecorder>(config.record_pattern);
    int ret = recorder->connectProducer(tail);
    if (ret < 0)
        return fail("recorder video connect", ret);
    ret = connectAudioOutput(config, pl, recorder, tail);
    if (ret < 0)
        return ret;
    if (config.record_segtime_ms > 0) {
        ret = recorder->setSegmentLimit(config.record_segtime_ms,
                                        ModuleRecorder::SEGMENT_DURATION_MS);
        if (ret < 0)
            return fail("recorder segment limit", ret);
    }
    if (config.record_keep > 0) {
        ret = recorder->setRetainedSegments(config.record_keep);
        if (ret < 0)
            return fail("recorder retained segments", ret);
    }
    ret = recorder->init();
    if (ret < 0)
        return fail("recorder init", ret);
    ff_info("record segments to: %s\n", config.record_pattern.c_str());
    return 0;
}
#endif

/* --port: 内置推流服务, 默认 RTSP, --push_type rtmp 切换 RTMP。 */
static int attachPushServer(const DemoConfig& config, Pipeline& pl,
                            const shared_ptr<ModuleMedia>& tail, int index)
{
    if (!config.push_enabled)
        return 0;

    string path = config.push_path.empty()
                      ? "/live/" + to_string(index)
                      : config.push_path;
    int ret;

    if (config.push_rtmp) {
        auto rtmp_server = make_shared<ModuleRtmpServer>(path.c_str(), config.push_port);
        ret = rtmp_server->connectProducer(tail);
        if (ret < 0)
            return fail("rtmp server video connect", ret);
        ret = connectAudioOutput(config, pl, rtmp_server, tail);
        if (ret < 0)
            return ret;
        rtmp_server->setBufferCount(0);
        rtmp_server->setSynchronize(pl.sync);
        ret = rtmp_server->init();
        if (ret < 0)
            return fail("rtmp server init", ret);
    } else {
        auto rtsp_server = make_shared<ModuleRtspServer>(path, config.push_port);
        ret = rtsp_server->connectProducer(tail);
        if (ret < 0)
            return fail("rtsp server video connect", ret);
        ret = connectAudioOutput(config, pl, rtsp_server, tail);
        if (ret < 0)
            return ret;
        rtsp_server->setSynchronize(pl.sync);
        ret = rtsp_server->init();
        if (ret < 0)
            return fail("rtsp server init", ret);
    }

    ff_info("start push stream: %s://<local ip>:%d%s\n",
            config.push_rtmp ? "rtmp" : "rtsp", config.push_port, path.c_str());
    return 0;
}

/* --rtmp_url: ModuleRtmpClient 以推流模式连接已有 RTMP 服务。 */
static int attachRtmpPublish(const DemoConfig& config, Pipeline& pl,
                             const shared_ptr<ModuleMedia>& tail)
{
    if (config.rtmp_url.empty())
        return 0;

    /* publish=0 表示推流输出 */
    auto rtmp_client = make_shared<ModuleRtmpClient>(config.rtmp_url,
                                                     ImagePara(), 0);
    int ret = rtmp_client->connectProducer(tail);
    if (ret < 0)
        return fail("rtmp publish connect", ret);
    rtmp_client->setSynchronize(pl.sync);
    ret = rtmp_client->init();
    if (ret < 0)
        return fail("rtmp publish init", ret);
    ff_info("rtmp client push to: %s\n", config.rtmp_url.c_str());
    return 0;
}

/* --gb28181_user_id 等: GB28181 客户端注册并向服务器推流。 */
static int attachGb28181(const DemoConfig& config, Pipeline& pl,
                         const shared_ptr<ModuleMedia>& tail)
{
    if (!config.gb28181_enabled)
        return 0;

    auto gb28181 = make_shared<ModuleGB28181Client>(config.gb28181_user_id,
                                                    "ffmedia");
    int ret = gb28181->connectProducer(tail);
    if (ret < 0)
        return fail("gb28181 connect", ret);
    gb28181->setSynchronize(pl.sync);
    /* realm 未指定时按国标常见配置回落到服务器 ID。 */
    const string& realm = config.gb28181_server_realm.empty()
                              ? config.gb28181_server_id
                              : config.gb28181_server_realm;
    gb28181->setServerConfig(config.gb28181_server_id, realm,
                             config.gb28181_server_ip,
                             config.gb28181_server_port);
    if (!config.gb28181_username.empty())
        gb28181->setAuthenticationInfo(config.gb28181_username,
                                       config.gb28181_password);
    ret = gb28181->init();
    if (ret < 0)
        return fail("gb28181 init", ret);
    return 0;
}

/* 挂接一个实例的全部输出分支:
 * 显示与音频回放接 RAW 数据, 其余输出接编码结果(未编码时为 RAW 本身)。 */
static int attachOutputs(const DemoConfig& config, Pipeline& pl,
                         const shared_ptr<ModuleMedia>& raw_tail,
                         int index, int display_count)
{
    int ret;

    /* 1) 显示 */
    if (config.drm_display) {
        ret = attachDrmDisplay(config, pl, raw_tail, index, display_count);
        if (ret < 0)
            return ret;
    }
#if OPENGL_SUPPORT
    else if (config.window_display) {
        ret = attachWindowDisplay(pl, raw_tail);
        if (ret < 0)
            return ret;
    }
#endif

    /* 2) 音频回放 */
#if AUDIO_SUPPORT
    ret = attachAudioPlayback(config, pl);
    if (ret < 0)
        return ret;
#endif

    /* 3) 编码: 其余输出分支挂到编码结果之后 */
    shared_ptr<ModuleMedia> tail;
    ret = attachEncoder(config, raw_tail, tail);
    if (ret < 0)
        return ret;

    /* 4) 文件 / 分片录像 */
    if (!config.output_filename.empty()) {
        ret = attachFileOutput(config, pl, tail);
        if (ret < 0)
            return ret;
    }
#if FFMPEG_SUPPORT
    ret = attachRecorder(config, pl, tail);
    if (ret < 0)
        return ret;
#endif

    /* 5) 推流服务 / RTMP 推流 / GB28181 */
    ret = attachPushServer(config, pl, tail, index);
    if (ret < 0)
        return ret;
    ret = attachRtmpPublish(config, pl, tail);
    if (ret < 0)
        return ret;
    return attachGb28181(config, pl, tail);
}

/* =========================================================================
 * 4. main
 * ========================================================================= */

namespace
{
volatile sig_atomic_t g_signal_stop = 0;
atomic_bool g_running(true);
atomic_bool g_failed(false);

void stopDemo(int)
{
    g_signal_stop = 1;
}

/* 输入源 EOS 时自动退出, 异常时标记失败 */
void onSourceStatus(const string& name, MediaStatus status)
{
    ff_info("%s status changed to %d\n", name.c_str(), (int)status);
    if (status == MediaStatus::EOS)
        g_running = false;
    else if (status == MediaStatus::ABNORMAL) {
        g_failed = true;
        g_running = false;
    }
}
}  // namespace

int main(int argc, char** argv)
{
    DemoConfig config;
    /* 解析失败时具体错误已经打印, 这里只提示查看帮助 */
    if (parseConfig(argc, argv, config) != 0) {
        ff_error("run '%s --help' to see the usage and examples\n", argv[0]);
        return 1;
    }

    const int count = max(1, config.instance_count);
    vector<Pipeline> instances((size_t)count);

    ff_info("\n\n==================== demo ====================\n");

    /* 1) 每个实例: 输入源 -> 解码 -> 缩放/转换 -> 音频采集 */
    for (int i = 0; i < count; i++) {
        DemoConfig instance_config = instanceConfig(config, i, count);
        int ret = buildPipeline(instance_config, instances[i]);
        if (ret < 0)
            return 1;
        instances[i].video_source->setMediaStatusChangeHooker(onSourceStatus);
    }

    /* 2) 输出分支: 每个实例各挂一套 */
    for (int i = 0; i < count; i++) {
        DemoConfig output_config = instanceConfig(config, i, count);
        int ret = attachOutputs(output_config, instances[i],
                                instances[i].raw_tail, i, count);
        if (ret < 0)
            return 1;
    }

    /* 未启用任何输出分支时给出体验提示 */
    if (!config.drm_display && !config.window_display
        && config.output_filename.empty() && !config.push_enabled
        && config.rtmp_url.empty() && !config.gb28181_enabled
        && config.dump_filename.empty()
#if FFMPEG_SUPPORT
        && config.record_pattern.empty()
#endif
    ) {
        ff_info(
            "note: no output branch is enabled, nothing visible will happen.\n"
            "      try '  %s %s -d 0' to display, or\n"
            "          '  %s %s -e h264 -m out.mp4' to transcode and save.\n",
            argv[0], config.input_source.c_str(), argv[0],
            config.input_source.c_str());
    }

    /* 3) 启动: start() 会递归启动下游模块 */
    signal(SIGINT, stopDemo);
    signal(SIGTERM, stopDemo);

    for (auto& instance : instances) {
        instance.video_source->start();
        instance.video_source->dumpPipe();
        if (instance.audio_source) {
            instance.audio_source->start();
            instance.audio_source->dumpPipe();
        }
    }

    /* 4) 等待结束: --duration 到时自动停止, 本地文件 EOS 自动退出,
     *    网络流用 Ctrl+C 停止 */
    const time_t deadline = config.duration_sec > 0
                                ? time(nullptr) + config.duration_sec
                                : 0;
    while (g_running.load() && !g_signal_stop
           && (deadline == 0 || time(nullptr) < deadline))
        sleep(1);
    if (!g_signal_stop)
        usleep(500000); /* 让下游消费完最后的缓冲 */

    /* 5) 停止: 并发停止所有输入源。stop() 会级联停止下游模块, 串行停止时
     *    先停的实例会停掉共享下游(多实例输出), 导致其余实例的输出缓冲
     *    滞留在队列中, 拖慢整个退出流程。 */
    {
        vector<thread> stop_threads;
        for (auto& instance : instances) {
            if (instance.audio_source)
                stop_threads.emplace_back(
                    [&instance]() { instance.audio_source->stop(); });
            if (instance.video_source)
                stop_threads.emplace_back(
                    [&instance]() { instance.video_source->stop(); });
        }
        for (auto& t : stop_threads) {
            if (t.joinable())
                t.join();
        }
    }

    for (auto& instance : instances) {
        if (instance.audio_source)
            instance.audio_source->dumpPipeSummary();
        if (instance.video_source)
            instance.video_source->dumpPipeSummary();
        if (instance.dump_file) {
            fclose(instance.dump_file);
            instance.dump_file = nullptr;
        }
    }

    return g_failed.load() ? 1 : 0;
}
