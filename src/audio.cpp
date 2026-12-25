// 板端音频控制。播放分支默认锁在 NULL，不占用扬声器或打开网络。
#include "audio.h"
#include "audio_debug.h"
#include "feedback_guard.h"
#include <sys/socket.h>
#include <unistd.h>
#include <cstdlib>
#include <iostream>
#include <sstream>

// ==================== 采集增强 ====================
namespace {
constexpr gint64 startup_timeout = 10 * G_USEC_PER_SEC;
constexpr gint64 silence_timeout = 5 * G_USEC_PER_SEC;
constexpr const char* default_settings = "50 1 1 1 1 0";

// 工厂存在才使用相应功能，插件缺失保留基础音频。
bool available(const char* name) {
    auto* factory = gst_element_factory_find(name);
    if (!factory) return false;
    gst_object_unref(factory);
    return true;
}

// 进程启动时从后端获得音量、NS、等级、AEC、HPF、AGC。
std::string initial_settings() {
    const char* settings = std::getenv("GF_AUDIO_SETTINGS");
    if (settings) return settings;
    return default_settings;
}

// 按 GStreamer 1.20.3 的属性及枚举配置，单声道 48 kHz。
void configure_dsp(GstElement* dsp, const std::string& processing) {
    int noise = 1, level = 1, echo = 1, high_pass = 1, gain = 0;
    std::istringstream(processing) >> noise >> level >> echo >> high_pass >> gain;
    g_object_set(dsp, "noise-suppression", noise, "noise-suppression-level", level,
                 "echo-cancel", echo, "high-pass-filter", high_pass, "gain-control", gain,
                 "probe", "speaker_reference", nullptr);
}

// 1.20.3 在 start/setup 中应用参数。阻塞上游后只重启滤波器，重连时重放粘性事件。
GstPadProbeReturn reset_filter(GstPad* upstream, GstPadProbeInfo*, gpointer user_data) {
    const auto& settings = *static_cast<std::string*>(user_data);
    GstPad* sink = gst_pad_get_peer(upstream);
    if (!sink) return GST_PAD_PROBE_REMOVE;
    GstElement* dsp = gst_pad_get_parent_element(sink);
    gst_pad_unlink(upstream, sink);
    gst_element_set_state(dsp, GST_STATE_NULL);
    configure_dsp(dsp, settings);
    gst_pad_link(upstream, sink);
    gst_element_sync_state_with_parent(dsp);
    gst_object_unref(dsp);
    gst_object_unref(sink);
    return GST_PAD_PROBE_REMOVE;
}
}

// 采集设备和编码器保持单实例。
std::string AudioControl::capture_filter() {
    const std::string gain_filter = "volume name=capture_volume ! ";
    if (available("webrtcdsp")) return "webrtcdsp name=capture_dsp ! " + gain_filter;
    std::cerr << "缺少 webrtcdsp，采集使用原始音频" << std::endl;
    return gain_filter;
}

// ==================== 对讲接收 ====================
// 在主管线进入 PAUSED 前创建 probe。播放支路可独立反复启停。
AudioControl::AudioControl(GstElement* pipeline) : pipeline_(pipeline) {
    // 编码器输入位于采集 DSP 之后，独立喊话时没有该节点。
    capture_guard_ = feedback::Guard::attach(pipeline_, "opus", "capture");
    const char* descriptor = std::getenv("GF_AUDIO_FD");
    if (descriptor) channel_ = std::atoi(descriptor);
    const bool probe = available("webrtcechoprobe");
    std::string branch =
        "rtspsrc name=talk_source protocols=tcp latency=80 drop-on-latency=true tcp-timeout=4000000 "
        "rtpopusdepay name=talk_depay ! opusdec name=talk_decoder ! "
        "audioconvert ! audioresample ! audio/x-raw,format=S16LE,layout=interleaved,rate=48000,channels=1 ! "
        "queue max-size-buffers=5 max-size-time=100000000 leaky=downstream ! volume name=speaker_volume ! ";
    if (probe) branch += "webrtcechoprobe name=speaker_reference ! ";
    branch += "audioconvert ! audio/x-raw,channels=2 ! alsasink name=speaker async=false "
              "provide-clock=false buffer-time=80000 latency-time=10000";
    GError* error = nullptr;
    playback_ = gst_parse_bin_from_description(branch.c_str(), FALSE, &error);
    if (error || !playback_) {
        if (error) std::cerr << "对讲插件不可用 " << error->message << std::endl;
        g_clear_error(&error);
        if (playback_) gst_object_unref(playback_);
        playback_ = nullptr;
    } else {
        gst_element_set_locked_state(playback_, TRUE);
        gst_bin_add(GST_BIN(pipeline_), playback_);
        // rtspsrc 每次从 NULL 启动都会重新生成 RTP pad，不能复用解析器的一次性延迟链接。
        auto* source = gst_bin_get_by_name(GST_BIN(playback_), "talk_source");
        auto* depay = gst_bin_get_by_name(GST_BIN(playback_), "talk_depay");
        g_signal_connect_object(source, "pad-added", G_CALLBACK(+[](GstElement*, GstPad* pad, gpointer target) {
            auto* sink = gst_element_get_static_pad(GST_ELEMENT(target), "sink");
            if (!gst_pad_is_linked(sink) && gst_pad_can_link(pad, sink)) {
                if (gst_pad_link(pad, sink) != GST_PAD_LINK_OK) std::cerr << "对讲 RTP 链接失败" << std::endl;
            }
            gst_object_unref(sink);
        }), depay, static_cast<GConnectFlags>(0));
        gst_object_unref(depay);
        gst_object_unref(source);
        auto* speaker = gst_bin_get_by_name(GST_BIN(playback_), "speaker");
        const char* device = std::getenv("GF_SPEAKER_DEVICE");
        if (!device) device = "plughw:0,0";
        g_object_set(speaker, "device", device, nullptr);
        // 默认保留同步，仅通过进程环境变量进行 A/B 诊断。
        const char* sync = std::getenv("GF_AUDIO_SYNC");
        if (sync && std::strcmp(sync, "0") == 0) g_object_set(speaker, "sync", FALSE, nullptr);
        const char* debug = std::getenv("GF_AUDIO_DEBUG");
        if (debug && std::strcmp(debug, "1") == 0) {
            diagnostics_ = std::make_unique<audio_debug::Diagnostics>(pipeline_, playback_);
        }
        // 原电平探针先读未处理信号，随后保护和用户音量依次作用于回声参考。
        playback_guard_ = feedback::Guard::attach(playback_, "speaker_volume", "playback");
        auto* pad = gst_element_get_static_pad(speaker, "sink");
        // 仅记录到达播放端的 PCM 时间，静音样本同样有效。
        gst_pad_add_probe(pad, GST_PAD_PROBE_TYPE_BUFFER,
            [](GstPad*, GstPadProbeInfo*, gpointer context) {
                static_cast<AudioControl*>(context)->last_buffer_ = g_get_monotonic_time();
                return GST_PAD_PROBE_OK;
            }, this, nullptr);
        gst_object_unref(pad);
        gst_object_unref(speaker);
    }
    if (!probe) std::cerr << "缺少 webrtcechoprobe，禁用 AEC" << std::endl;
    apply_settings(initial_settings(), true);
    report("idle");
}

// 主管线销毁前显式停止锁定的子管线。
AudioControl::~AudioControl() {
    if (channel_ >= 0) close(channel_);
}

// 只向父进程报告状态和插件可用性。
void AudioControl::report(const char* state) {
    if (channel_ < 0) return;
    std::ostringstream result;
    result << state << ' ' << available("webrtcdsp") << ' '
           << (playback_ && available("webrtcechoprobe")) << ' ' << (playback_ != nullptr);
    const auto packet = result.str();
    send(channel_, packet.data(), packet.size(), MSG_NOSIGNAL | MSG_DONTWAIT);
}

// 复用原本的 probe，避免 DSP 持有旧实例。
void AudioControl::play(const std::string& url) {
    if (!playback_) {
        report("error");
        return;
    }
    stop_playback();
    auto* source = gst_bin_get_by_name(GST_BIN(playback_), "talk_source");
    g_object_set(source, "location", url.c_str(), nullptr);
    gst_object_unref(source);
    started_ = g_get_monotonic_time();
    if (diagnostics_) diagnostics_->start(started_);
    report("starting");
    gst_element_set_base_time(playback_, gst_element_get_base_time(pipeline_));
    if (gst_element_set_state(playback_, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE) {
        stop_playback();
        report("error");
    }
}

// 声卡仅在实际对讲期间打开。
void AudioControl::stop_playback() {
    if (playback_) gst_element_set_state(playback_, GST_STATE_NULL);
    if (playback_guard_) playback_guard_->reset();
    started_ = 0;
    last_buffer_ = 0;
    playing_ = false;
}

// 音量使用线性软件增益，跳过与上次相同的处理参数。
void AudioControl::apply_settings(const std::string& settings, bool initial) {
    int volume = 50, noise = 1, level = 1, echo = 1, high_pass = 1, gain = 0;
    std::istringstream input(settings);
    if (!(input >> volume >> noise >> level >> echo >> high_pass >> gain)) return;
    // 兼容旧后端的六项设置。仅调整环境音，不修改 ALSA 或回声参考。
    int capture_percent = 100;
    if (!(input >> capture_percent)) capture_percent = 100;
    auto* capture = gst_bin_get_by_name(GST_BIN(pipeline_), "capture_volume");
    if (capture) {
        g_object_set(capture, "volume", CLAMP(capture_percent, 0, 100) / 100.0, nullptr);
        gst_object_unref(capture);
    }
    if (playback_) {
        if (diagnostics_) {
            const char* origin = "set";
            if (initial) {
                origin = "GF_AUDIO_SETTINGS";
                if (!std::getenv("GF_AUDIO_SETTINGS")) origin = "default";
            }
            std::cerr << "AUDIO settings=" << origin << " requested_percent=" << volume << std::endl;
        }
        auto* control = gst_bin_get_by_name(GST_BIN(playback_), "speaker_volume");
        g_object_set(control, "volume", CLAMP(volume, 0, 100) / 100.0, nullptr);
        gst_object_unref(control);
    }
    if (!playback_ || !available("webrtcechoprobe")) echo = 0;
    std::ostringstream next;
    next << noise << ' ' << level << ' ' << echo << ' ' << high_pass << ' ' << gain;
    if (processing_ == next.str()) return;
    auto* dsp = gst_bin_get_by_name(GST_BIN(pipeline_), "capture_dsp");
    if (!dsp) return;
    if (processing_.empty()) {
        configure_dsp(dsp, next.str());
    } else {
        auto* sink = gst_element_get_static_pad(dsp, "sink");
        auto* upstream = gst_pad_get_peer(sink);
        gst_pad_add_probe(upstream, GST_PAD_PROBE_TYPE_IDLE, reset_filter, new std::string(next.str()),
            [](gpointer text) { delete static_cast<std::string*>(text); });
        gst_object_unref(upstream);
        gst_object_unref(sink);
    }
    processing_ = next.str();
    gst_object_unref(dsp);
}

// 动态分支启动时 RTSP 可能尚未协商完成，只重算本地播放延迟，避免改变视频发布时序。
void AudioControl::update_latency() {
    if (!started_ || !playback_) return;
    const bool applied = gst_bin_recalculate_latency(GST_BIN(playback_));
    if (!applied && diagnostics_) std::cerr << "AUDIO latency_query_failed" << std::endl;
}

// 对讲错误只停止接收支路，保留原有采集和视觉线程。
bool AudioControl::handle_error(GstMessage* message) {
    if (!playback_ || !gst_object_has_as_ancestor(message->src, GST_OBJECT(playback_))) return false;
    stop_playback();
    report("error");
    return true;
}

// 本地有界消息，父进程退出时关闭整个受管进程。
bool AudioControl::poll_commands() {
    if (capture_guard_) capture_guard_->poll();
    if (playback_guard_) playback_guard_->poll();
    if (channel_ < 0) return true;
    char packet[1024];
    const auto length = recv(channel_, packet, sizeof(packet), MSG_DONTWAIT);
    if (length == 0) return false;
    if (length > 0) {
        std::string command(packet, length);
        if (command == "stop") {
            stop_playback();
            report("idle");
        } else if (command.rfind("play rtsp://127.0.0.1:", 0) == 0) {
            play(command.substr(5));
        } else if (command.rfind("set ", 0) == 0) {
            apply_settings(command.substr(4));
        }
    }
    if (!started_) return true;
    const auto now = g_get_monotonic_time();
    if (diagnostics_) diagnostics_->poll(now);
    const auto last = last_buffer_.load();
    if (last && !playing_) {
        update_latency();
        playing_ = true;
        report("playing");
    }
    if ((!last && now - started_ > startup_timeout) || (last && now - last > silence_timeout)) {
        stop_playback();
        report("error");
    }
    return true;
}
