// GStreamer 采集和推流入口。
#pragma once

#include "media_config.h"
#include <csignal>

// 退出时释放设备，运行失败返回非零值。
int run_pipeline(const MediaConfig& config, const volatile std::sig_atomic_t& stop_requested);
