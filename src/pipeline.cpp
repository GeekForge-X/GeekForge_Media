// 单路 MJPG 摄像头与 ALSA 麦克风共用一个 RTSP 会话。
#include "pipeline.h"
#include "publisher_rtcp.h"
#include "audio.h"
#include "yolov8/vision.h"
#include <gst/gst.h>
#include <gst/app/gstappsink.h>
#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <dlfcn.h>
#include <functional>
#include <poll.h>
#include <thread>
#include <unistd.h>
#include <iostream>
#include <iomanip>
#include <sstream>

// ==================== 管线配置 ====================
// 保留解码后的 tee 供后续分流，拥塞时仅保留最近两帧。
static std::string describe_pipeline(const MediaConfig& config) {
    std::ostringstream pipeline;
    pipeline << "rtspclientsink name=publisher "
             << "v4l2src name=camera do-timestamp=true ! "
             << "image/jpeg,width=" << config.width << ",height=" << config.height
             << ",framerate=30/1 ! mppjpegdec ! tee name=frames "
             << "frames. ! queue max-size-buffers=2 max-size-bytes=0 max-size-time=0 leaky=downstream ! "
             << "mpph264enc name=encoder rc-mode=vbr bps=" << config.video_bitrate_bps
             << " gop=30 ! h264parse config-interval=-1 ! publisher. ";

    // 不强制主链路协商格式。只保存最新一帧，关闭视觉时不参与预卷。
    pipeline << "frames. ! queue max-size-buffers=1 max-size-bytes=0 max-size-time=0 leaky=downstream ! "
             << "appsink name=det_sink max-buffers=1 drop=true sync=false async=false "
             << "enable-last-sample=false wait-on-eos=false ";

    // 双声道硬件采集，统一转换为单声道处理和编码。
    pipeline << "alsasrc name=microphone ! audio/x-raw,format=S16LE,rate=48000,channels=2 ! "
             << "audioconvert ! audioresample ! "
             << "audio/x-raw,format=S16LE,layout=interleaved,rate=48000,channels=1 ! "
             << AudioControl::capture_filter()
             << "opusenc name=opus bitrate="
             << config.audio_bitrate_bps << " ! publisher.";
    return pipeline.str();
}

// 直接设置设备和地址，避免将外部字符串作为管线语法解析。
static void set_text(GstElement* pipeline, const char* name, const char* property,
                     const std::string& text) {
    GstElement* element = gst_bin_get_by_name(GST_BIN(pipeline), name);
    g_object_set(element, property, text.c_str(), nullptr);
    gst_object_unref(element);
}

// 插件可能拒绝超出范围的属性并沿用默认值，启动前核对实际设置。
static bool check_bitrate(GstElement* pipeline, const char* name, const char* property,
                          int expected_bps) {
    GstElement* encoder = gst_bin_get_by_name(GST_BIN(pipeline), name);
    GValue bitrate = G_VALUE_INIT;
    GValue converted = G_VALUE_INIT;
    g_object_get_property(G_OBJECT(encoder), property, &bitrate);
    g_value_init(&converted, G_TYPE_INT64);
    const bool matches = g_value_transform(&bitrate, &converted)
                         && g_value_get_int64(&converted) == expected_bps;
    if (!matches) {
        std::cerr << name << " 不接受目标码率 " << expected_bps << " bps" << std::endl;
    }
    g_value_unset(&converted);
    g_value_unset(&bitrate);
    gst_object_unref(encoder);
    return matches;
}

// ==================== 视觉旁路 ====================
// Web 只通过所持有子进程的标准输入写入 1/0，独立启动不读取终端。
static void vision_loop(GstAppSink* sink, const MediaConfig& config, const std::atomic_bool& stopping) {
    using namespace std::chrono;
    // 由 appsink 等待新帧，推理结束后直接获取最新帧。
    const bool controlled = std::getenv("GF_VISION_PIPE") != nullptr;
    MediaConfig selected = config;
    bool enabled = config.vision_enabled;
    unsigned generation = 0;
    unsigned sequence = 0;
    unsigned window_frames = 0;
    VisionTiming timing;
    auto window_start = steady_clock::now();
    int udp = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    sockaddr_in target{};
    target.sin_family = AF_INET;
    target.sin_port = htons(config.detection_udp_port);
    if (udp < 0 || inet_pton(AF_INET, config.detection_udp_host.c_str(), &target.sin_addr) != 1) {
        if (udp >= 0) close(udp);
        std::cerr << "视觉 UDP 初始化失败" << std::endl;
        return;
    }

    void* library = nullptr;
    const VisionApi* api = nullptr;
    auto release = [&]() {
        if (api) api->stop();
        api = nullptr;
    };
    while (!stopping) {
        if (controlled) {
            pollfd input{STDIN_FILENO, POLLIN, 0};
            int timeout = 0;
            if (!enabled) timeout = 100;
            if (poll(&input, 1, timeout) > 0) {
                char command;
                if (read(input.fd, &command, 1) != 1) break;
                release();
                // 每条命令固定一个字节，切换时先释放上一轮模型。
                enabled = true;
                switch (command) {
                    case '1': selected.vision_model = "yolov8"; break;
                    case '2': selected.vision_model = "retinaface"; break;
                    case '3': selected.vision_model = "yolov8_pose"; break;
                    case '4': selected.vision_model = "yolov8_seg"; break;
                    default: enabled = false; break;
                }
                ++generation;
                sequence = 0;
            }
        } else if (!enabled) {
            break;
        }
        if (!enabled) continue;
        const char* error = "";
        std::string payload;
        try {
            if (!api) {
                if (!library) library = dlopen("$ORIGIN/libgeekforge_vision.so", RTLD_NOW | RTLD_LOCAL);
                if (library) {
                    auto get_api = reinterpret_cast<decltype(&vision_api_v2)>(dlsym(library, "vision_api_v2"));
                    if (get_api) api = get_api();
                }
                if (api) {
                    error = api->start(selected);
                    window_start = steady_clock::now();
                    window_frames = 0;
                    timing = {};
                } else {
                    std::cerr << dlerror() << std::endl;
                    error = "视觉模块或运行库缺失";
                }
            }
            if (!*error) {
                timing.previous = steady_clock::now();
                error = api->detect(sink, payload, timing);
                timing.record(timing.post);
            }
        } catch (const std::exception& exception) {
            std::cerr << exception.what() << std::endl;
            error = "视觉处理异常";
        }
        if (*error) {
            std::cerr << error << std::endl;
            payload = std::string(",\"error\":\"") + error + "\"";
            enabled = false;
            release();
        }
        if (!payload.empty()) {
            std::ostringstream json;
            json << "{\"pid\":" << getpid() << ",\"generation\":" << generation
                 << ",\"frame_seq\":" << ++sequence << payload << '}';
            const auto packet = json.str();
            if (sendto(udp, packet.data(), packet.size(), MSG_DONTWAIT,
                       reinterpret_cast<sockaddr*>(&target), sizeof(target)) < 0) {
                perror("视觉 UDP");
                enabled = false;
                release();
            }
        }
        if (!enabled || payload.empty()) continue;
        timing.record(timing.udp);
        ++window_frames;
        const auto now = steady_clock::now();
        const double elapsed = duration<double>(now - window_start).count();
        if (elapsed >= 5) {
            std::ostringstream report;
            report << std::fixed << std::setprecision(2)
                   << selected.vision_model << " " << window_frames / elapsed << " FPS"
                   << " | avg ms: wait=" << timing.wait / window_frames
                   << " prep=" << timing.prepare / window_frames
                   << " input=" << timing.input / window_frames
                   << " run=" << timing.run / window_frames
                   << " output=" << timing.output / window_frames
                   << " post=" << timing.post / window_frames
                   << " udp=" << timing.udp / window_frames
                   << " total=" << elapsed * 1000 / window_frames;
            std::cout << report.str() << std::endl;
            window_start = now;
            window_frames = 0;
            timing = {};
        }
    }
    release();
    if (library) dlclose(library);
    close(udp);
}

// ==================== 总线与退出 ====================
// 每 100 ms 检查退出请求，管线启动不代表发布成功。
static int monitor_bus(GstBus* bus, AudioControl& audio,
                       const volatile std::sig_atomic_t& stop_requested) {
    const auto events = static_cast<GstMessageType>(GST_MESSAGE_ERROR | GST_MESSAGE_EOS | GST_MESSAGE_LATENCY);
    while (!stop_requested && audio.poll_commands()) {
        GstMessage* message = gst_bus_timed_pop_filtered(bus, 100 * GST_MSECOND, events);
        if (message) {
            if (GST_MESSAGE_TYPE(message) == GST_MESSAGE_LATENCY) {
                audio.update_latency();
                gst_message_unref(message);
                continue;
            }
            if (GST_MESSAGE_TYPE(message) == GST_MESSAGE_ERROR) {
                GError* error = nullptr;
                gchar* details = nullptr;
                gst_message_parse_error(message, &error, &details);
                std::cerr << GST_OBJECT_NAME(message->src) << " 错误 ";
                if (error) {
                    std::cerr << error->message;
                }
                std::cerr << std::endl;
                if (details) {
                    std::cerr << details << std::endl;
                }
                g_clear_error(&error);
                g_free(details);
                const bool talk_error = audio.handle_error(message);
                gst_message_unref(message);
                if (talk_error) continue;
                return 1;
            }
            gst_message_unref(message);
            std::cerr << "媒体流已结束（EOS）" << std::endl;
            break;
        }

    }
    return 0;
}

// 管线解析失败时也可能返回部分管线，所有路径均需释放引用。
int run_pipeline(const MediaConfig& config, const volatile std::sig_atomic_t& stop_requested) {
    // 仅喊话时不初始化摄像头、采集声卡或视觉线程。
    if (std::getenv("GF_TALK_ONLY")) {
        auto* pipeline = gst_pipeline_new("talk_only");
        AudioControl audio(pipeline);
        auto* bus = gst_element_get_bus(pipeline);
        gst_element_set_state(pipeline, GST_STATE_PLAYING);
        const int result = monitor_bus(bus, audio, stop_requested);
        audio.stop_playback();
        gst_element_set_state(pipeline, GST_STATE_NULL);
        gst_object_unref(bus);
        gst_object_unref(pipeline);
        return result;
    }
    GError* error = nullptr;
    GstElement* pipeline = gst_parse_launch(describe_pipeline(config).c_str(), &error);
    if (error || !pipeline) {
        if (error) {
            std::cerr << "管线创建失败 " << error->message << std::endl;
            g_clear_error(&error);
        }
        if (pipeline) {
            gst_object_unref(pipeline);
        }
        return 1;
    }
    set_text(pipeline, "camera", "device", config.camera_device);
    set_text(pipeline, "microphone", "device", config.audio_device);
    GstElement* publisher = gst_bin_get_by_name(GST_BIN(pipeline), "publisher");
    g_signal_connect(publisher, "new-manager", G_CALLBACK(publisher_rtcp::on_manager), nullptr);
    gst_object_unref(publisher);
    set_text(pipeline, "publisher", "location", config.rtsp_url);
    if (!check_bitrate(pipeline, "encoder", "bps", config.video_bitrate_bps)
        || !check_bitrate(pipeline, "opus", "bitrate", config.audio_bitrate_bps)) {
        gst_object_unref(pipeline);
        return 1;
    }
    AudioControl audio(pipeline);
    GstBus* bus = gst_element_get_bus(pipeline);
    int exit_code = 1;
    if (gst_element_set_state(pipeline, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE) {
        std::cerr << "无法启动采集，请检查权限、设备占用和插件" << std::endl;
    } else {
        std::cout << "已请求推流 " << config.width << "x" << config.height
                  << "，请在媒体服务器确认轨道" << std::endl;
        GstElement* sink = gst_bin_get_by_name(GST_BIN(pipeline), "det_sink");
        std::atomic_bool stopping{false};
        std::thread worker;
        try {
            worker = std::thread(vision_loop, GST_APP_SINK(sink), std::cref(config), std::ref(stopping));
        } catch (const std::exception& error) {
            std::cerr << "视觉线程启动失败 " << error.what() << std::endl;
        }
        exit_code = monitor_bus(bus, audio, stop_requested);
        stopping = true;
        if (worker.joinable()) worker.join();
        gst_object_unref(sink);
    }
    audio.stop_playback();
    gst_element_set_state(pipeline, GST_STATE_NULL);
    gst_object_unref(bus);
    gst_object_unref(pipeline);
    return exit_code;
}
