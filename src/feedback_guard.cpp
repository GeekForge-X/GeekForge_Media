// 反馈保护算法及 GStreamer 适配。仅使用传入的 PCM，不另起线程或排队音频。
#include "feedback_guard.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace feedback {
namespace {
// ==================== 检测门限（初始值，待板端标定） ====================
constexpr float bin_hz = float(rate) / window_size;
constexpr int first_bin = int(200 / bin_hz) + 1; // 下限 Hz，提高可排除更多低频机械声
constexpr int last_bin = int(10000 / bin_hz);    // 上限 Hz，降低可忽略高频噪声
constexpr int neighbor_bins = 10;     // 单侧背景宽度，增大可平滑局部起伏
constexpr int drift_bins = 2;         // 相对起始峰的容差，增大允许更宽的漂移
constexpr float min_rms = -34;        // dBFS，提高可减少背景声误触发
constexpr float min_peak = -30;       // dBFS，提高可排除弱峰
constexpr float prominence = 15;      // dB，提高要求更突出
constexpr float narrow_ratio = .65f;  // 三格能量占比，提高要求更集中
constexpr float full_ratio = .55f;    // 全谱占比，提高可抑制带外泄漏
constexpr float growth = 5;           // dB，增大要求上升更快
constexpr int rising_steps = 6;       // 连续历史中的上升次数，提高可过滤突发声
constexpr float rise_db = .15f;       // 单步最小增量 dB，增大可过滤微小波动
constexpr float strong_rms = -10;     // dBFS，提高可减少强音误判
constexpr float strong_peak = -7;     // dBFS，提高要求更高的峰值
constexpr float strong_ratio = .78f;  // 强音集中度，降低可容忍更多削波谐波
constexpr int strong_confirm = 40;    // ms，延长可排除更长提示音
constexpr int normal_confirm = 100;   // ms，延长可排除短暂稳定峰

constexpr int event_gap_ms = 100;     // ms，无关联信号达到此间隔后必须重新确认
constexpr int sustain_confirm = 40;   // ms，加长可排除较短的同频干扰
constexpr float sustain_rms = -26;    // dBFS，提高可排除较弱的残留音
constexpr float sustain_peak = -23;   // dBFS，提高要求更强的连续峰
constexpr float sustain_ratio = .75f; // 提高可减少正常语音维持保护的概率

// ==================== 增益和时间（时间单位 ms） ====================
constexpr float level_one = .25118864f; // -12 dB，降低可加大初次衰减
constexpr float level_two = .03162278f; // -30 dB，降低可加强抑制
constexpr int deepen_ms = 100;          // 缩短可更早进入强制衰减
constexpr int mute_ms = 240;            // 缩短可更早切断持续异常
constexpr int mute_hold = 800;          // 增大可延长切断时间
constexpr int recovery_hold = 1000;     // 增大可延长确认安静的时间
constexpr int recovery_duration = 2000; // 增大可减慢增益恢复
constexpr int attack_ms = 5;            // 增大可减缓突变
constexpr int repeat_window = 10000;    // 增大可覆盖间隔更长的复发
constexpr int repeat_hold = 300;       // 每次复发追加等待，增大可减少反复恢复
constexpr int max_extra = 1500;         // 追加等待上限，增大更保守
constexpr int ceiling = 32000;          // PCM 峰值上限，调低增加余量，不补偿弱信号

// 对功率取对数，静音按 -120 dB 记录。
float power_db(float power) {
    return 10 * std::log10(std::max(power, 1e-12f));
}
} // namespace

// 预计算周期 Hann 窗，复用正向 FFT 计划。
Guard::Guard(const char* direction, bool debug)
    : direction_(direction), debug_(debug), fft_(gst_fft_f32_new(window_size, FALSE), gst_fft_f32_free) {
    for (int i = 0; i < window_size; ++i) {
        hann_[i] = .5f - .5f * std::cos(2 * G_PI * i / window_size);
    }
}

// 数据不连续时只丢弃旧频谱，不让丢包解除正在生效的保护。
void Guard::clear_history() {
    sustained_ms_ = 0;
    filled_ = history_index_ = strong_ms_ = anchor_bin_ = current_.stable_ms = 0;
}

// 停止播放后清空本路的所有跨会话状态。
void Guard::reset() {
    clear_history();
    current_ = {};
    repeat_ms_ = 0;
    confirmed_hz_ = 0;
    target_ = 1;
    pending_ = last_log_ = 0;
    fresh_ = valid_format_ = false;
}

// ==================== 滑窗分析 ====================
// 任意大小的块均按样本推进。原始输入进入滑窗后立即输出，无需等待整窗。
void Guard::process(int16_t* samples, size_t count) {
    constexpr float attack = 1000.f / (rate * attack_ms);
    constexpr float release = 1000.f / (rate * recovery_duration);
    for (size_t i = 0; i < count; ++i) {
        input_[filled_++] = samples[i] / 32768.f;
        if (filled_ == window_size) {
            analyze();
            filled_ -= hop;
            std::memmove(input_.data(), input_.data() + hop, filled_ * sizeof(float));
        }
        float& gain = current_.gain;
        if (gain > target_) gain = std::max(target_, gain - attack);
        else if (gain < target_) gain = std::min(target_, gain + release);
        const int output = std::lrintf(samples[i] * gain);
        samples[i] = static_cast<int16_t>(std::clamp(output, -ceiling, ceiling));
    }
}

// 峰左右各纳入一格抵消窗泄漏。邻域背景排除峰和两侧过渡格。
void Guard::analyze() {
    float squares = 0, peak = 0;
    for (int i = 0; i < window_size; ++i) {
        squares += input_[i] * input_[i];
        peak = std::max(peak, std::abs(input_[i]));
        window_[i] = input_[i] * hann_[i];
    }
    current_.rms_db = power_db(squares / window_size);
    current_.peak_db = power_db(peak * peak);
    gst_fft_f32_fft(fft_.get(), window_.data(), spectrum_.data());
    float band = 0, total = 0;
    int dominant = first_bin;
    for (int i = 0; i < bins; ++i) {
        const auto& bin = spectrum_[i];
        power_[i] = bin.r * bin.r + bin.i * bin.i;
        total += power_[i];
        if (i < first_bin || i > last_bin) continue;
        band += power_[i];
        if (power_[i] > power_[dominant]) dominant = i;
    }
    float narrow = 0, neighbors = 0;
    int count = 0;
    for (int i = std::max(first_bin, dominant - neighbor_bins);
         i <= std::min(last_bin, dominant + neighbor_bins); ++i) {
        const int distance = std::abs(i - dominant);
        if (distance <= 1) narrow += power_[i];
        if (distance > 2) {
            neighbors += power_[i];
            ++count;
        }
    }
    current_.frequency_hz = dominant * bin_hz;
    if (band == 0) current_.frequency_hz = 0;
    current_.ratio = narrow / std::max(band, 1e-12f);
    current_.prominence_db = power_db(power_[dominant]) - power_db(neighbors / count);
    const bool candidate = current_.rms_db >= min_rms && current_.peak_db >= min_peak
        && current_.ratio >= narrow_ratio && current_.prominence_db >= prominence
        && narrow >= full_ratio * total;
    if (!candidate || std::abs(dominant - anchor_bin_) > drift_bins) {
        anchor_bin_ = dominant;
        current_.stable_ms = strong_ms_ = history_index_ = 0;
    }
    current_.growth_db = 0;
    int rising = 0;
    if (candidate) {
        const float tone_db = power_db(narrow);
        if (current_.stable_ms >= growth_frames * interval) {
            float previous = history_[history_index_];
            current_.growth_db = tone_db - previous;
            for (int i = 1; i < growth_frames; ++i) {
                const float next = history_[(history_index_ + i) % growth_frames];
                if (next - previous >= rise_db) ++rising;
                previous = next;
            }
            if (tone_db - previous >= rise_db) ++rising;
        }
        history_[history_index_] = tone_db;
        history_index_ = (history_index_ + 1) % growth_frames;
        current_.stable_ms = std::min(current_.stable_ms + interval, 3600000);
    }
    if (candidate && current_.rms_db >= strong_rms && current_.peak_db >= strong_peak
        && current_.ratio >= strong_ratio) {
        strong_ms_ = std::min(strong_ms_ + interval, strong_confirm);
    } else {
        strong_ms_ = 0;
    }
    const bool growing = current_.stable_ms >= normal_confirm && current_.growth_db >= growth
        && rising >= rising_steps;
    const State before = current_.state;
    protect(candidate, strong_ms_ >= strong_confirm, growing);
    if (debug_) publish(current_.new_event || before != current_.state);
}

// ==================== 保护与恢复 ====================
// 新事件必须重新确认。短暂中断后，仅允许连续、足够强的同频峰维持上一事件。
void Guard::protect(bool candidate, bool strong, bool growing) {
    auto& sample = current_;
    auto& state = sample.state;
    sample.candidate = candidate;
    sample.strong = strong;
    sample.growing = growing;
    sample.reason = "none";
    repeat_ms_ = std::max(0, repeat_ms_ - interval);

    const bool protected_now = state != State::normal && state != State::recovering;
    const bool related = protected_now && sample.active_ms > 0 && sample.quiet_ms < event_gap_ms
        && std::abs(sample.frequency_hz - confirmed_hz_) <= drift_bins * bin_hz;
    const bool confirmed = strong || growing;
    sample.new_event = confirmed && !related;
    if (sample.new_event) {
        ++sample.triggers;
        sample.trigger_frequency_hz = sample.frequency_hz;
        if (strong) sample.trigger_reason = "strong";
        else sample.trigger_reason = "growing";
        if (repeat_ms_) sample.extra_hold_ms = std::min(max_extra, sample.extra_hold_ms + repeat_hold);
        else sample.extra_hold_ms = 0;
        sample.active_ms = 0;
    }

    if (confirmed) confirmed_hz_ = sample.frequency_hz;
    if ((related || confirmed) && candidate && sample.rms_db >= sustain_rms
        && sample.peak_db >= sustain_peak && sample.ratio >= sustain_ratio) {
        sustained_ms_ = std::min(sustain_confirm, sustained_ms_ + interval);
    } else {
        sustained_ms_ = 0;
    }
    const bool sustained = related && sustained_ms_ >= sustain_confirm && sample.stable_ms >= sustain_confirm;
    if (confirmed || sustained) {
        if (strong) sample.reason = "strong";
        else if (growing) sample.reason = "growing";
        else sample.reason = "same_tone";
        repeat_ms_ = repeat_window;
        sample.quiet_ms = 0;
        sample.active_ms = std::min(mute_ms, sample.active_ms + interval);
        if (state == State::mute || sample.active_ms >= mute_ms) {
            state = State::mute;
            target_ = 0;
        } else if (strong || state == State::suppress || sample.active_ms >= deepen_ms) {
            state = State::suppress;
            target_ = std::min(sample.gain, level_two);
        } else {
            state = State::attenuate;
            target_ = std::min(sample.gain, level_one);
        }
    } else if (protected_now) {
        // quiet_ms 表示未确认异常的时间。正常语音和普通候选都允许计时。
        sample.reason = "hold";
        sample.quiet_ms += interval;
        if (state == State::mute && sample.quiet_ms >= mute_hold) {
            state = State::suppress;
            target_ = level_two;
            sample.quiet_ms = 0;
            sample.active_ms = 0;
        } else if (state != State::mute && sample.quiet_ms >= recovery_hold + sample.extra_hold_ms) {
            state = State::recovering;
            target_ = 1;
        }
    }
    if (state == State::recovering) {
        sample.reason = "recovering";
        if (sample.gain >= 1) {
            state = State::normal;
            sample.reason = "none";
            sample.active_ms = sample.quiet_ms = 0;
        }
    }
    if (!repeat_ms_) sample.extra_hold_ms = 0;
    sample.target_gain = target_;
    // 假定此后没有新异常，估算剩余等待和线性爬升时间。
    sample.recovery_remaining_ms = 0;
    if (state != State::normal) {
        float start_gain = target_;
        if (state == State::recovering) start_gain = sample.gain;
        else {
            sample.recovery_remaining_ms = recovery_hold + sample.extra_hold_ms - sample.quiet_ms;
            if (state == State::mute) {
                sample.recovery_remaining_ms += mute_hold;
                start_gain = level_two;
            }
        }
        sample.recovery_remaining_ms += std::lround((1 - start_gain) * recovery_duration);
    }
}

// ==================== 非阻塞诊断 ====================
// 流线程只尝试传递定长快照，不等待日志输出。
void Guard::publish(bool event) {
    std::unique_lock<std::mutex> lock(log_lock_, std::try_to_lock);
    if (!lock) return;
    latest_ = current_;
    fresh_ = true;
    if (event && pending_ < events_.size()) events_[pending_++] = current_;
}

// 主循环打印状态变化及最近一窗的秒报，增益为采样时的实际值。
void Guard::poll() {
    if (!debug_) return;
    std::array<Reading, 9> logs;
    size_t count = 0;
    const auto now = g_get_monotonic_time();
    {
        std::lock_guard<std::mutex> lock(log_lock_);
        count = pending_;
        std::copy_n(events_.begin(), pending_, logs.begin());
        pending_ = 0;
        if (fresh_ && now - last_log_ >= G_USEC_PER_SEC) {
            latest_.new_event = false; // 秒报不能重复标记独立触发。
            logs[count++] = latest_;
            last_log_ = now;
            fresh_ = false;
        }
    }
    constexpr const char* names[] = {"normal", "attenuate", "suppress", "mute", "recovering"};
    for (size_t i = 0; i < count; ++i) {
        const auto& sample = logs[i];
        std::fprintf(stderr, "FEEDBACK %s state=%s rms_db=%.1f peak_db=%.1f dominant_frequency_hz=%.1f "
            "peak_prominence_db=%.1f energy_ratio=%.3f growth_db=%.1f stable_duration_ms=%d "
            "protection_gain=%.4f target_gain=%.4f attenuation_db=%.1f trigger_count=%u "
            "candidate=%d strong=%d growing=%d new_event=%d trigger_reason=%s reason=%s "
            "trigger_frequency_hz=%.1f quiet_ms=%d active_ms=%d extra_hold_ms=%d recovery_remaining_ms=%d\n",
            direction_, names[static_cast<int>(sample.state)], sample.rms_db, sample.peak_db,
            sample.frequency_hz, sample.prominence_db, sample.ratio, sample.growth_db,
            sample.stable_ms, sample.gain, sample.target_gain, power_db(sample.gain * sample.gain), sample.triggers,
            sample.candidate, sample.strong, sample.growing, sample.new_event, sample.trigger_reason,
            sample.reason, sample.trigger_frequency_hz, sample.quiet_ms, sample.active_ms,
            sample.extra_hold_ms, sample.recovery_remaining_ms);
    }
}

// ==================== 管线接入 ====================
// 关闭保护时不创建 FFT 或安装探针。独立喊话没有编码器。
std::unique_ptr<Guard> Guard::attach(GstElement* pipeline, const char* element, const char* direction) {
    if (g_strcmp0(g_getenv("GF_AUDIO_FEEDBACK_GUARD"), "0") == 0) return {};
    auto* target = gst_bin_get_by_name(GST_BIN(pipeline), element);
    if (!target) return {};
    auto* pad = gst_element_get_static_pad(target, "sink");
    gst_object_unref(target);
    const bool debug = g_strcmp0(g_getenv("GF_AUDIO_FEEDBACK_DEBUG"), "1") == 0;
    auto guard = std::make_unique<Guard>(direction, debug);
    const auto types = GstPadProbeType(GST_PAD_PROBE_TYPE_BUFFER | GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM);
    gst_pad_add_probe(pad, types, filter, guard.get(), nullptr);
    gst_object_unref(pad);
    return guard;
}

// CAPS 变化时重新校验格式。只在写权限有效时修改样本，保留 PTS 和其它元数据。
GstPadProbeReturn Guard::filter(GstPad*, GstPadProbeInfo* info, gpointer context) {
    auto& guard = *static_cast<Guard*>(context);
    if (GST_PAD_PROBE_INFO_TYPE(info) & GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM) {
        auto* event = GST_PAD_PROBE_INFO_EVENT(info);
        if (GST_EVENT_TYPE(event) == GST_EVENT_CAPS) {
            GstCaps* caps = nullptr;
            gst_event_parse_caps(event, &caps);
            const auto* format = gst_caps_get_structure(caps, 0);
            int channels = 0, sample_rate = 0;
            guard.valid_format_ = gst_structure_has_name(format, "audio/x-raw")
                && g_strcmp0(gst_structure_get_string(format, "format"), "S16LE") == 0
                && g_strcmp0(gst_structure_get_string(format, "layout"), "interleaved") == 0
                && gst_structure_get_int(format, "rate", &sample_rate) && sample_rate == rate
                && gst_structure_get_int(format, "channels", &channels) && channels == 1;
            guard.clear_history();
        }
        return GST_PAD_PROBE_OK;
    }
    auto* buffer = GST_PAD_PROBE_INFO_BUFFER(info);
    if (!guard.valid_format_ || !buffer) return GST_PAD_PROBE_OK;
    if (GST_BUFFER_FLAG_IS_SET(buffer, GST_BUFFER_FLAG_DISCONT)) guard.clear_history();
    const size_t bytes = gst_buffer_get_size(buffer);
    if (!bytes || bytes % sizeof(int16_t)) return GST_PAD_PROBE_OK;
    buffer = gst_buffer_make_writable(buffer);
    GST_PAD_PROBE_INFO_DATA(info) = buffer;
    if (!buffer) return GST_PAD_PROBE_DROP;
    GstMapInfo map{};
    if (gst_buffer_map(buffer, &map, GST_MAP_READWRITE)) {
        if (GST_BUFFER_FLAG_IS_SET(buffer, GST_BUFFER_FLAG_GAP)) std::memset(map.data, 0, map.size);
        guard.process(reinterpret_cast<int16_t*>(map.data), map.size / sizeof(int16_t));
        gst_buffer_unmap(buffer, &map);
    }
    return GST_PAD_PROBE_OK;
}
} // namespace feedback
