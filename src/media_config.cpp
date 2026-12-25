// 解析命令行，限定摄像头档位与编码参数。
#include "media_config.h"

#include <charconv>
#include <cmath>
#include <stdexcept>

// ==================== 参数校验 ====================
// 拒绝溢出、负数和带单位的码率。
static int parse_bitrate(const std::string& text) {
    int bitrate_bps = 0;
    const char* end = text.data() + text.size();
    const auto result = std::from_chars(text.data(), end, bitrate_bps);
    if (result.ec != std::errc{} || result.ptr != end || bitrate_bps <= 0) {
        throw std::invalid_argument("码率必须为正整数，单位 bps");
    }
    return bitrate_bps;
}

static int parse_port(const std::string& text) {
    int port = 0;
    const char* end = text.data() + text.size();
    const auto result = std::from_chars(text.data(), end, port);
    if (result.ec != std::errc{} || result.ptr != end || port < 1 || port > 65535) {
        throw std::invalid_argument("UDP 端口必须是 1 到 65535 的整数");
    }
    return port;
}

static float parse_confidence(const std::string& text) {
    std::size_t parsed = 0;
    float confidence = 0.0f;
    try {
        confidence = std::stof(text, &parsed);
    } catch (const std::exception&) {
        throw std::invalid_argument("置信度必须是 0 到 1 的有限数值");
    }
    if (parsed != text.size() || !std::isfinite(confidence) || confidence < 0.0f || confidence > 1.0f) {
        throw std::invalid_argument("置信度必须是 0 到 1 的有限数值");
    }
    return confidence;
}

// 先选档再覆盖码率，避免受命令行顺序影响。
MediaConfig parse_config(int argc, char** argv) {
    MediaConfig config;
    std::string resolution = "1080p";
    int requested_bitrate_bps = 0;
    for (int index = 1; index < argc; index += 2) {
        const std::string option = argv[index];
        if (index + 1 >= argc || !argv[index + 1][0]) {
            throw std::invalid_argument("缺少参数值 " + option);
        }
        const std::string argument = argv[index + 1];
        if (option == "--resolution") {
            resolution = argument;
        } else if (option == "--camera-device") {
            config.camera_device = argument;
        } else if (option == "--audio-device") {
            config.audio_device = argument;
        } else if (option == "--rtsp-url") {
            config.rtsp_url = argument;
        } else if (option == "--video-bitrate-bps") {
            requested_bitrate_bps = parse_bitrate(argument);
        } else if (option == "--audio-bitrate-bps") {
            config.audio_bitrate_bps = parse_bitrate(argument);
        } else if (option == "--enable-vision") {
            if (argument != "true" && argument != "false") {
                throw std::invalid_argument("视觉开关只能是 true 或 false");
            }
            config.vision_enabled = argument == "true";
        } else if (option == "--vision-model") {
            if (argument != "yolov8" && argument != "retinaface"
                && argument != "yolov8_pose" && argument != "yolov8_seg") {
                throw std::invalid_argument("未知视觉模型");
            }
            config.vision_model = argument;
        } else if (option == "--model-path") {
            config.model_path = argument;
        } else if (option == "--labels-path") {
            config.labels_path = argument;
        } else if (option == "--detection-udp-host") {
            config.detection_udp_host = argument;
        } else if (option == "--detection-udp-port") {
            config.detection_udp_port = parse_port(argument);
        } else if (option == "--detection-confidence") {
            config.detection_confidence = parse_confidence(argument);
        } else {
            throw std::invalid_argument("未知参数 " + option);
        }
    }
    if (resolution == "720p") {
        config.width = 1280;
        config.height = 720;
        config.video_bitrate_bps = 3000000;
    } else if (resolution != "1080p") {
        throw std::invalid_argument("仅支持 720p 和 1080p");
    }
    if (requested_bitrate_bps > 0) {
        config.video_bitrate_bps = requested_bitrate_bps;
    }
    if (config.camera_device.front() != '/' || config.rtsp_url.rfind("rtsp://", 0) != 0) {
        throw std::invalid_argument("请检查摄像头绝对路径和 RTSP 地址");
    }
    return config;
}
