// 媒体程序入口，处理参数和退出信号。
#include "pipeline.h"
#include <gst/gst.h>
#include <iostream>

static volatile std::sig_atomic_t stop_requested = 0;

// 信号中只记录退出请求，由主循环负责清理。
static void request_stop(int) {
    stop_requested = 1;
}

// 参数错误返回 2，管线失败返回 1。
int main(int argc, char** argv) {
    MediaConfig config;
    try {
        config = parse_config(argc, argv);
    } catch (const std::exception& error) {
        std::cerr << error.what() << std::endl;
        return 2;
    }
    std::signal(SIGINT, request_stop);
    std::signal(SIGTERM, request_stop);
    gst_init(nullptr, nullptr);
    const int exit_code = run_pipeline(config, stop_requested);
    gst_deinit();
    return exit_code;
}
