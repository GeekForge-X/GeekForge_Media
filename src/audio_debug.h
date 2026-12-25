// 对讲 PCM 诊断。仅在 GF_AUDIO_DEBUG=1 时安装探针，主循环按秒汇总。
#pragma once
#include <gst/gst.h>
#include <gst/base/gstbasesink.h>
#include <array>
#include <cmath>
#include <cstring>
#include <iostream>
#include <mutex>
#include <sstream>

namespace audio_debug {
// 一秒窗口内的累计量，时间戳取最后一个缓冲。
struct Window {
    guint64 buffers = 0, samples = 0, nonzero = 0, squares = 0;
    int peak = 0;
    GstClockTime pts = GST_CLOCK_TIME_NONE;
    GstClockTime running = GST_CLOCK_TIME_NONE;
    GstClockTime arrival = GST_CLOCK_TIME_NONE;
};

// 单个固定 pad 的格式、时间段和采样窗口。
struct Meter {
    const char* label = nullptr;
    GstElement* pipeline = nullptr;
    GstSegment segment{};
    char format[32]{};
    int rate = 0, channels = 0;
    std::mutex lock;
    Window window;

    // 读取实际协商格式和流内 Segment，不能使用主管线时间替代媒体时间。
    void event(GstEvent* event) {
        std::lock_guard<std::mutex> guard(lock);
        if (GST_EVENT_TYPE(event) == GST_EVENT_SEGMENT) {
            gst_event_copy_segment(event, &segment);
        } else if (GST_EVENT_TYPE(event) == GST_EVENT_CAPS) {
            GstCaps* caps = nullptr;
            gst_event_parse_caps(event, &caps);
            const auto* fields = gst_caps_get_structure(caps, 0);
            const char* name = gst_structure_get_string(fields, "format");
            if (name) g_strlcpy(format, name, sizeof(format));
            gst_structure_get_int(fields, "rate", &rate);
            gst_structure_get_int(fields, "channels", &channels);
        }
    }

    // 每个缓冲只读映射一次，样本循环不持锁，不打印、不保存原声。
    void measure(GstBuffer* buffer) {
        const auto arrival = gst_element_get_current_running_time(pipeline);
        Window block;
        GstMapInfo map{};
        if (std::strcmp(format, "S16LE") == 0 && gst_buffer_map(buffer, &map, GST_MAP_READ)) {
            block.samples = map.size / 2;
            for (gsize i = 0; i < block.samples; ++i) {
                const int sample = static_cast<gint16>(GST_READ_UINT16_LE(map.data + 2 * i));
                block.squares += sample * sample;
                if (sample) ++block.nonzero;
                block.peak = std::max(block.peak, std::abs(sample));
            }
            gst_buffer_unmap(buffer, &map);
        }
        std::lock_guard<std::mutex> guard(lock);
        ++window.buffers;
        window.samples += block.samples;
        window.squares += block.squares;
        window.nonzero += block.nonzero;
        window.peak = std::max(window.peak, block.peak);
        window.pts = GST_BUFFER_PTS(buffer);
        window.arrival = arrival;
        window.running = GST_CLOCK_TIME_NONE;
        if (segment.format == GST_FORMAT_TIME && GST_CLOCK_TIME_IS_VALID(window.pts)) {
            window.running = gst_segment_to_running_time(&segment, GST_FORMAT_TIME, window.pts);
        }
    }

    // IDLE 或 NULL 状态下清除上次播放的协商数据。
    void reset() {
        window = {};
        gst_segment_init(&segment, GST_FORMAT_UNDEFINED);
        format[0] = 0;
        rate = channels = 0;
    }
};

// 无效时钟不能显示为零毫秒。
inline std::string milliseconds(GstClockTime time) {
    if (!GST_CLOCK_TIME_IS_VALID(time)) return "NA";
    return std::to_string(time / GST_MSECOND);
}

// 以有符号 16 位满幅为基准，区分无数据与真实静音。
inline std::string dbfs(double amplitude, guint64 count) {
    if (!count) return "NA";
    if (!amplitude) return "-inf";
    return std::to_string(20 * std::log10(amplitude / 32768.0));
}

// 每个窗口由总线线程读取，离开临界区后再格式化。
inline void summarize(std::ostream& out, Meter& meter) {
    if (!meter.label) return;
    Window data;
    std::string format;
    int rate, channels;
    {
        std::lock_guard<std::mutex> guard(meter.lock);
        data = meter.window;
        meter.window = {};
        format = meter.format;
        rate = meter.rate;
        channels = meter.channels;
    }
    double rms = 0;
    if (data.samples) rms = std::sqrt(static_cast<double>(data.squares) / data.samples);
    out << "\nPCM " << meter.label << " rms_db=" << dbfs(rms, data.samples)
        << " peak_db=" << dbfs(data.peak, data.samples) << " nonzero=" << data.nonzero
        << " samples=" << data.samples << " buffers=" << data.buffers
        << " format=" << format << " rate=" << rate << " channels=" << channels
        << " pts_ms=" << milliseconds(data.pts) << " segment_rt_ms=" << milliseconds(data.running)
        << " arrival_rt_ms=" << milliseconds(data.arrival);
}

// 诊断对象仅在播放分支存在时创建，生命周期覆盖所有流线程。
class Diagnostics {
    std::array<Meter, 5> meters_;
    gint64 last_report_ = 0;
    GstElement* pipeline_;
    GstElement* branch_;

    // 通过固定 pad 观察下游事件与缓冲，不改变数据流。
    void attach(Meter& meter, const char* label, const char* element, const char* pad_name) {
        auto* target = gst_bin_get_by_name(GST_BIN(branch_), element);
        if (!target) return;
        auto* pad = gst_element_get_static_pad(target, pad_name);
        meter.pipeline = pipeline_;
        meter.label = label;
        auto types = static_cast<GstPadProbeType>(GST_PAD_PROBE_TYPE_BUFFER | GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM);
        gst_pad_add_probe(pad, types, [](GstPad*, GstPadProbeInfo* info, gpointer context) {
            auto& meter = *static_cast<Meter*>(context);
            if (info->type & GST_PAD_PROBE_TYPE_BUFFER) meter.measure(GST_PAD_PROBE_INFO_BUFFER(info));
            else meter.event(GST_PAD_PROBE_INFO_EVENT(info));
            return GST_PAD_PROBE_OK;
        }, &meter, nullptr);
        gst_object_unref(pad);
        gst_object_unref(target);
    }

    // 允许检查尚未分配时钟的分支。
    static const char* clock_name(GstClock* clock) {
        if (!clock) return "NA";
        return GST_OBJECT_NAME(clock);
    }

    // 原样输出 sink 提供的字段，版本缺失时明确标为不可用。
    static void sink_stats(std::ostream& out, GstElement* sink) {
        GstStructure* stats = nullptr;
        if (g_object_class_find_property(G_OBJECT_GET_CLASS(sink), "stats")) {
            g_object_get(sink, "stats", &stats, nullptr);
        }
        for (const char* field : {"rendered", "dropped"}) {
            guint64 count = 0;
            out << ' ' << field << '=';
            if (stats && gst_structure_get_uint64(stats, field, &count)) out << count;
            else out << "NA";
        }
        if (stats) gst_structure_free(stats);
    }

public:
    // 采样点顺序与 RTSP 播放链一致。
    Diagnostics(GstElement* pipeline, GstElement* branch) : pipeline_(pipeline), branch_(branch) {
        attach(meters_[0], "decoded", "talk_decoder", "src");
        attach(meters_[1], "before_volume", "speaker_volume", "sink");
        attach(meters_[2], "after_volume", "speaker_volume", "src");
        attach(meters_[3], "after_probe", "speaker_reference", "src");
        attach(meters_[4], "before_alsa", "speaker", "sink");
    }

    // 每轮 play 从新的统计窗口开始。
    void start(gint64 now) {
        last_report_ = now;
        for (auto& meter : meters_) meter.reset();
    }

    // 查询运行中实际使用的时钟、基准时间、音量和渲染计数。
    void poll(gint64 now) {
        if (now - last_report_ < G_USEC_PER_SEC) return;
        last_report_ = now;
        auto* sink = gst_bin_get_by_name(GST_BIN(branch_), "speaker");
        auto* volume = gst_bin_get_by_name(GST_BIN(branch_), "speaker_volume");
        auto* parent_clock = gst_element_get_clock(pipeline_);
        auto* branch_clock = gst_element_get_clock(branch_);
        auto* sink_clock = gst_element_get_clock(sink);
        gdouble gain = 0;
        gboolean mute = FALSE, sync = FALSE, provide = FALSE;
        g_object_get(volume, "volume", &gain, "mute", &mute, nullptr);
        g_object_get(sink, "sync", &sync, "provide-clock", &provide, nullptr);
        std::ostringstream out;
        out << "AUDIO volume=" << gain << " mute=" << mute << " sync=" << sync << " provide_clock=" << provide
            << " pipeline_rt_ms=" << milliseconds(gst_element_get_current_running_time(pipeline_))
            << " base_ms=" << milliseconds(gst_element_get_base_time(pipeline_))
            << " branch_base_ms=" << milliseconds(gst_element_get_base_time(branch_))
            << " sink_base_ms=" << milliseconds(gst_element_get_base_time(sink))
            << " clock=" << clock_name(parent_clock)
            << " branch_clock=" << clock_name(branch_clock)
            << " sink_clock=" << clock_name(sink_clock)
            << " shared_clock=" << (parent_clock && parent_clock == branch_clock && branch_clock == sink_clock);
        out << " latency_ms=" << milliseconds(gst_base_sink_get_latency(GST_BASE_SINK(sink)));
        sink_stats(out, sink);
        for (auto& meter : meters_) summarize(out, meter);
        std::cerr << out.str() << std::endl;
        if (parent_clock) gst_object_unref(parent_clock);
        if (branch_clock) gst_object_unref(branch_clock);
        if (sink_clock) gst_object_unref(sink_clock);
        gst_object_unref(volume);
        gst_object_unref(sink);
    }
};
}
