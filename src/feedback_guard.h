// 单路 S16LE 单声道反馈保护。检测使用原始样本，平滑增益只作用于输出。
#pragma once
#include <gst/fft/gstfftf32.h>
#include <gst/gst.h>
#include <array>
#include <memory>
#include <mutex>

// ==================== 分析配置 ====================
namespace feedback {
constexpr int rate = 48000;             // Hz，与管线协商值一致
constexpr int window_size = 1024;       // 点数增大可提高频率分辨率，同时增加首次确认时间
constexpr int hop = 480;                // 采样点，减小可缩短判断间隔
constexpr int interval = hop * 1000 / rate;
constexpr int growth_frames = 10;       // 增长历史长度，增大可覆盖更慢的爬升
constexpr int bins = window_size / 2 + 1;

// 状态表示当前目标，实际增益逐样本跟随。
enum class State { normal, attenuate, suppress, mute, recovering };

// 单次分析快照，仅音频线程更新，主线程读取副本。
struct Reading {
    State state = State::normal;
    float rms_db = -120;
    float peak_db = -120;
    float frequency_hz = 0;
    float prominence_db = 0;
    float ratio = 0;
    float growth_db = 0;
    int stable_ms = 0;
    float gain = 1;
    float target_gain = 1;
    unsigned triggers = 0;
    bool candidate = false;
    bool strong = false;
    bool growing = false;
    bool new_event = false;
    const char* trigger_reason = "none";
    const char* reason = "none";
    float trigger_frequency_hz = 0;
    int quiet_ms = 0;
    int active_ms = 0;
    int extra_hold_ms = 0;
    int recovery_remaining_ms = 0;
};

// 每个实例只由一个流线程处理。停止流后才能重置整个会话。
class Guard {
public:
    explicit Guard(const char* direction, bool debug = false);
    static std::unique_ptr<Guard> attach(GstElement* pipeline, const char* element, const char* direction);
    void reset();
    void process(int16_t* samples, size_t count);
    void poll();
    // 仅供离线测试在同一线程内取样。
    Reading reading() const { return current_; }

private:
    static GstPadProbeReturn filter(GstPad* pad, GstPadProbeInfo* info, gpointer context);
    void clear_history();
    void analyze();
    void protect(bool candidate, bool strong, bool growing);
    void publish(bool event);

    const char* direction_;
    bool debug_;
    bool valid_format_ = false;
    std::unique_ptr<GstFFTF32, decltype(&gst_fft_f32_free)> fft_;
    std::array<float, window_size> hann_, input_, window_;
    std::array<GstFFTF32Complex, bins> spectrum_;
    std::array<float, bins> power_;
    std::array<float, growth_frames> history_;
    int filled_ = 0;
    int history_index_ = 0;
    int anchor_bin_ = 0;
    int strong_ms_ = 0;
    float confirmed_hz_ = 0; // 仅由强音或增长确认更新，普通候选不能移动参照频率。
    int sustained_ms_ = 0;  // 连续满足同频维持门限的时间。
    int repeat_ms_ = 0;
    float target_ = 1;
    Reading current_;

    // 诊断缓冲有界。流线程抢不到锁时直接放弃该条日志。
    std::mutex log_lock_;
    std::array<Reading, 8> events_;
    size_t pending_ = 0;
    Reading latest_;
    bool fresh_ = false;
    gint64 last_log_ = 0;
};
} // namespace feedback
