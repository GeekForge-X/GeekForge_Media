// 本地测试仅用合成视频和音频代替摄像头与声卡采集，复用正式播放分支。
#include "audio.h"
#include <iostream>

// 有视频时保留真实 DSP，其余输出均丢弃。
int main(int argc, char** argv) {
    gst_init(&argc, &argv);
    GstElement* pipeline = nullptr;
    if (argc == 1) {
        pipeline = gst_pipeline_new("talk_only");
    } else {
        const std::string description =
            "videotestsrc is-live=true ! video/x-raw,width=320,height=180 ! fakesink "
            "audiotestsrc is-live=true ! audio/x-raw,format=S16LE,rate=48000,channels=1 ! "
            + AudioControl::capture_filter() + "opusenc name=opus ! fakesink";
        GError* error = nullptr;
        pipeline = gst_parse_launch(description.c_str(), &error);
        if (error) {
            std::cerr << error->message << std::endl;
            return 1;
        }
    }
    AudioControl audio(pipeline);
    auto* bus = gst_element_get_bus(pipeline);
    gst_element_set_state(pipeline, GST_STATE_PLAYING);
    int result = 0;
    while (audio.poll_commands()) {
        auto events = static_cast<GstMessageType>(GST_MESSAGE_ERROR | GST_MESSAGE_LATENCY);
        auto* message = gst_bus_timed_pop_filtered(bus, 50 * GST_MSECOND, events);
        if (!message) continue;
        if (GST_MESSAGE_TYPE(message) == GST_MESSAGE_LATENCY) {
            audio.update_latency();
            gst_message_unref(message);
            continue;
        }
        GError* error = nullptr;
        gst_message_parse_error(message, &error, nullptr);
        std::cerr << error->message << std::endl;
        g_clear_error(&error);
        gst_message_unref(message);
        result = 1;
        break;
    }
    audio.stop_playback();
    gst_element_set_state(pipeline, GST_STATE_NULL);
    gst_object_unref(bus);
    gst_object_unref(pipeline);
    return result;
}
