// 对讲播放分支和采集端音频处理，共用主管线的时钟与回声参考。
#pragma once
#include <gst/gst.h>
#include <atomic>
#include <string>
#include <memory>

namespace feedback { class Guard; }
namespace audio_debug { class Diagnostics; }

// 与 FastAPI 经继承的本地套接字交换状态，不占用视觉控制管道。
class AudioControl {
public:
    explicit AudioControl(GstElement* pipeline);
    ~AudioControl();
    bool poll_commands();
    void update_latency();
    bool handle_error(GstMessage* message);
    void stop_playback();
    static std::string capture_filter();

private:
    void report(const char* state);
    void play(const std::string& url);
    void apply_settings(const std::string& settings, bool initial = false);
    GstElement* pipeline_;
    GstElement* playback_ = nullptr;
    std::unique_ptr<audio_debug::Diagnostics> diagnostics_;
    std::unique_ptr<feedback::Guard> playback_guard_;
    std::unique_ptr<feedback::Guard> capture_guard_;
    int channel_ = -1;
    bool playing_ = false;
    gint64 started_ = 0;
    std::atomic<gint64> last_buffer_{0};
    std::string processing_;
};
