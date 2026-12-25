#pragma once
#include "../media_config.h"
#include <gst/app/gstappsink.h>
#include <chrono>

// 视觉线程按五秒窗口累计各阶段墙钟耗时，毫秒为单位。
struct VisionTiming {
    using Clock = std::chrono::steady_clock;
    Clock::time_point previous = Clock::now();
    double wait = 0, prepare = 0, input = 0, run = 0, output = 0, post = 0, udp = 0;

    void record(double& stage) {
        const auto now = Clock::now();
        stage += std::chrono::duration<double, std::milli>(now - previous).count();
        previous = now;
    }
};

// 单个工作线程独占模型。返回空字符串表示初始化或推理成功。
struct VisionApi {
    const char* (*start)(const MediaConfig&);
    const char* (*detect)(GstAppSink*, std::string&, VisionTiming&);
    void (*stop)();
};

extern "C" const VisionApi* vision_api_v2();
