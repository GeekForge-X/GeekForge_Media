// 媒体启动参数及板端默认设备。
#pragma once

#include <string>

// 分辨率决定采集尺寸，显式码率优先于档位默认值。
struct MediaConfig {
    std::string camera_device = "/dev/v4l/by-id/usb-DH-261117-K_HL-02_01.00.00-video-index0";
    std::string audio_device = "hw:0,0";
    std::string rtsp_url = "rtsp://127.0.0.1:554/live/camera01";
    int width = 1920;
    int height = 1080;
    int video_bitrate_bps = 6000000;
    int audio_bitrate_bps = 64000;

    // 视觉推理默认关闭，开启时复用当前摄像头和管线。
    bool vision_enabled = false;
    std::string vision_model = "yolov8";
    std::string models_directory = "/home/geekforge/GeekForge_Media/models";
    std::string model_path = "/home/geekforge/GeekForge_Media/models/yolov8/yolov8.rknn";
    std::string labels_path = "/home/geekforge/GeekForge_Media/models/yolov8/coco_80_labels_list.txt";
    std::string detection_udp_host = "127.0.0.1";
    int detection_udp_port = 8888;
    float detection_confidence = 0.60f;
};

// 解析独立运行或 Web 传入的参数，非法输入抛出异常。
MediaConfig parse_config(int argc, char** argv);
