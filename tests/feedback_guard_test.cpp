// 合成 PCM 回归、GStreamer 用户音量与旁路对照。所有输出都只进入内存。
#include "feedback_guard.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <iostream>
#include <random>
#include <vector>
#include <stdexcept>

using feedback::Guard;
using feedback::State;
using Pcm = std::vector<int16_t>;
constexpr int samples_ms = feedback::rate / 1000;
constexpr double radians = 2 * G_PI / feedback::rate;

// 即使 Release 构建定义了 NDEBUG 也必须检查结果。
void check(bool passed, const char* reason) {
    if (!passed) throw std::runtime_error(reason);
}

// 生成连续相位的定频、增长或缓慢漂移单音。
Pcm tone(int duration_ms, double hz, double amplitude, double db_per_second = 0, double drift = 0) {
    Pcm pcm(samples_ms * duration_ms);
    for (size_t i = 0; i < pcm.size(); ++i) {
        const double seconds = double(i) / feedback::rate;
        const double phase = radians * i * (hz + drift * seconds / 2);
        const double level = std::min(.95, amplitude * std::pow(10., db_per_second * seconds / 20));
        pcm[i] = std::lrint(32767 * level * std::sin(phase));
    }
    return pcm;
}

// 计算指定时间区间的最大绝对样本，包含负满幅。
int peak(const Pcm& pcm, int start_ms, int end_ms) {
    int maximum = 0;
    for (int i = start_ms * samples_ms; i < end_ms * samples_ms; ++i) {
        maximum = std::max(maximum, std::abs(int(pcm.at(i))));
    }
    return maximum;
}

// ==================== 误判和触发时间 ====================
// 每次测试先模拟新的会话。
void expect_normal(Pcm pcm) {
    Guard guard("capture");
    guard.process(nullptr, 0);
    guard.process(pcm.data(), pcm.size());
    check(!guard.reading().triggers, "正常音频误触发");
    check(peak(pcm, 0, pcm.size() / samples_ms) <= 32000, "削波限制失效");
}

// 复现实机故障。先注入强啸叫，再交替输入 160 ms 静音和 40 ms 弱单音。
void intermittent(double hz, bool initial) {
    Guard guard("playback");
    if (initial) {
        auto loud = tone(120, 2015.625, .7);
        guard.process(loud.data(), loud.size());
        check(guard.reading().state == State::suppress, "强音未进入二级保护");
    }
    int restored_ms = 0;
    for (int cycle = 0; cycle < 25; ++cycle) {
        Pcm block(200 * samples_ms);
        const auto weak = tone(40, hz, .1);
        std::copy(weak.begin(), weak.end(), block.begin() + 160 * samples_ms);
        for (int ms = 0; ms < 200; ++ms) {
            guard.process(block.data() + ms * samples_ms, samples_ms);
            if (!restored_ms && guard.reading().gain == 1) restored_ms = cycle * 200 + ms + 1;
        }
    }
    const auto after = guard.reading();
    Pcm silence(2000 * samples_ms);
    guard.process(silence.data(), silence.size());
    const auto last = guard.reading();
    std::cout << "initial=" << initial << " hz=" << hz << " restored_ms=" << restored_ms
              << " count5=" << after.triggers << " gain5=" << after.gain
              << " count7=" << last.triggers << " gain7=" << last.gain << std::endl;
    const unsigned expected = static_cast<unsigned>(initial);
    check(after.triggers == expected && last.triggers == expected, "弱间歇信号重复计数");
    check(after.gain == 1 && last.gain == 1 && restored_ms <= 3100, "正常输入未按时恢复");
    check(after.extra_hold_ms == 0 && after.recovery_remaining_ms == 0, "弱候选延长等待");
}

// 保持原多谐波模拟语音的包络和频谱，延长时间覆盖完整恢复。
Pcm simulated_speech(int seconds) {
    Pcm pcm(seconds * feedback::rate);
    for (size_t i = 0; i < pcm.size(); ++i) {
        double speech = 0;
        for (int harmonic = 1; harmonic <= 6; ++harmonic) {
            speech += std::sin(radians * 168 * harmonic * i);
        }
        pcm[i] = 5000 * speech * (.7 + .3 * std::sin(radians * 4 * i));
    }
    return pcm;
}

// 确认普通输入不打断恢复，也不需要先补静音。
void recover_with(Pcm background) {
    Guard guard("playback");
    auto loud = tone(120, 2015.625, .7);
    guard.process(loud.data(), loud.size());
    guard.process(background.data(), background.size());
    const auto result = guard.reading();
    check(result.triggers == 1 && result.gain == 1 && result.state == State::normal, "非静音恢复");
}

// 校验强音降至稳定中等电平后的维持，以及保护等级不变时的新事件快照。
void event_identity() {
    Guard guard("capture", true);
    auto loud = tone(120, 2015.625, .7);
    guard.process(loud.data(), loud.size());
    guard.poll();
    auto changed = tone(120, 3000, .7);
    guard.process(changed.data(), changed.size());
    guard.poll();
    auto second = guard.reading();
    check(second.state == State::suppress && second.triggers == 2, "异频强音未独立确认");
    check(second.trigger_frequency_hz == 3000 && second.extra_hold_ms == 300, "复发标记");
    auto plateau = tone(6000, 3000, .25);
    guard.process(plateau.data(), plateau.size());
    const auto held = guard.reading();
    check(!held.strong && !held.growing && held.triggers == 2, "持续音重复计数");
    check(held.state == State::mute && held.gain == 0 && held.quiet_ms == 0, "同频持续保护丢失");
    guard.poll();
}

// 覆盖实机复现、异频短音、连续背景和复发。
void recovery_regressions() {
    for (double hz : {234.375, 2500.}) {
        intermittent(hz, true);
        intermittent(hz, false);
    }
    intermittent(2015.625, true);
    recover_with(simulated_speech(4));
    Pcm noise(4 * feedback::rate);
    std::mt19937 random(43);
    for (auto& sample : noise) sample = int(random() % 200) - 100;
    recover_with(noise);
    auto beep = tone(20, 4000, .8);
    beep.resize(4 * feedback::rate);
    recover_with(beep);
    event_identity();
}

// 固定随机种子。模拟语音使用多个幅度相近的谐波和缓慢变化的包络。
void normal_inputs() {
    Pcm pcm(feedback::rate);
    expect_normal(pcm);
    pcm[5000] = -32768;
    pcm[5001] = 32767;
    expect_normal(pcm);
    std::mt19937 random(42);
    for (int amplitude : {100, 30000}) {
        for (auto& sample : pcm) sample = int(random() % (2 * amplitude)) - amplitude;
        expect_normal(pcm);
    }
    expect_normal(simulated_speech(1));
    pcm = tone(20, 3000, .9);
    pcm.resize(feedback::rate);
    expect_normal(pcm);
    expect_normal(tone(1000, 440, .25));
    expect_normal(tone(1000, 100, .9));
    expect_normal(tone(1000, 13000, .9));
}

// 按一毫秒观测状态，并与整块输入逐样本核对。
void trigger(Pcm pcm, bool strong, int hz) {
    Guard guard("playback"), whole("capture");
    auto reference = pcm;
    whole.process(reference.data(), reference.size());
    int first = 0;
    for (size_t i = 0; i < pcm.size(); i += samples_ms) {
        guard.process(pcm.data() + i, samples_ms);
        if (!first && guard.reading().triggers) {
            first = i / samples_ms + 1;
            State expected = State::attenuate;
            if (strong) expected = State::suppress;
            check(guard.reading().state == expected, "首次保护等级");
        }
    }
    check(pcm == reference && first > 0 && first <= 150, "分块不一致或保护延迟");
    check(guard.reading().state == State::mute && guard.reading().triggers == 1, "持续反馈反复恢复");
    const int residual = peak(pcm, first + 6, first + 70);
    const int original = peak(tone(250, hz, .8), 0, 250);
    if (strong) check(first <= 60 && residual <= original * .032, "强音保护");
    check(peak(pcm, 450, 1000) == 0, "静音残留");
    std::cout << "hz=" << hz << " first_ms=" << first << " settled_peak=" << residual << '\n';
}

// ==================== 各级衰减和恢复 ====================
// 低电平直流仅用作测量增益斜率的探针。
void recovery() {
    Guard guard("playback"), other("capture");
    auto pcm = tone(600, 2500, .04, 60);
    const auto original = pcm;
    guard.process(pcm.data(), pcm.size());
    for (int start : {140, 250}) {
        const double ratio = double(peak(pcm, start, start + 20)) / peak(original, start, start + 20);
        const double db = 20 * std::log10(ratio);
        double expected = -12;
        if (start == 250) expected = -30;
        check(std::abs(db - expected) < .15, "实际衰减");
        std::cout << "attenuation_db=" << db << '\n';
    }
    check(other.reading().gain == 1 && guard.reading().gain == 0, "方向隔离");
    Pcm quiet(2000 * samples_ms, 10000);
    guard.process(quiet.data(), quiet.size());
    check(peak(quiet, 0, 790) == 0 && guard.reading().state == State::recovering, "恢复等待");
    for (size_t i = 1; i < quiet.size(); ++i) {
        check(quiet[i] >= quiet[i - 1] && quiet[i] - quiet[i - 1] <= 1, "恢复增益跳变");
    }
    auto repeat = tone(500, 1000, .8);
    guard.process(repeat.data(), repeat.size());
    check(guard.reading().triggers == 2 && guard.reading().gain == 0, "恢复期间再次反馈");
    Pcm silence(2100 * samples_ms);
    guard.process(silence.data(), silence.size());
    check(guard.reading().gain <= .032f, "重复保护未延长");
    silence.resize(5000 * samples_ms);
    guard.process(silence.data(), silence.size());
    check(guard.reading().state == State::normal && guard.reading().gain == 1, "未自动恢复");
    guard.reset();
    check(!guard.reading().triggers, "跨会话状态");
}

// 在真实 volume 元件上读回第十个缓冲，验证用户增益与保护串联。无声卡输出。
Pcm volume_output(bool enabled, double volume, bool install = true) {
    if (enabled) g_unsetenv("GF_AUDIO_FEEDBACK_GUARD");
    else g_setenv("GF_AUDIO_FEEDBACK_GUARD", "0", TRUE);
    auto* pipeline = gst_parse_launch(
        "audiotestsrc samplesperbuffer=480 num-buffers=10 freq=1000 volume=0.8 ! "
        "audio/x-raw,rate=48000,channels=1,format=S16LE,layout=interleaved ! "
        "volume name=user ! fakesink name=output", nullptr);
    std::unique_ptr<Guard> guard;
    if (install) guard = Guard::attach(pipeline, "user", "playback");
    check(bool(guard) == enabled, "旁路开关");
    auto* user = gst_bin_get_by_name(GST_BIN(pipeline), "user");
    g_object_set(user, "volume", volume, nullptr);
    auto* bus = gst_element_get_bus(pipeline);
    gst_element_set_state(pipeline, GST_STATE_PLAYING);
    auto* eos = gst_bus_timed_pop_filtered(bus, 3 * GST_SECOND, GST_MESSAGE_EOS);
    check(eos, "合成管线超时");
    gst_message_unref(eos);
    auto* sink = gst_bin_get_by_name(GST_BIN(pipeline), "output");
    GstSample* last = nullptr;
    g_object_get(sink, "last-sample", &last, nullptr);
    Pcm output(480);
    check(last && gst_buffer_extract(gst_sample_get_buffer(last), 0, output.data(), 960) == 960, "读取输出");
    gst_sample_unref(last);
    gst_element_set_state(pipeline, GST_STATE_NULL);
    gst_object_unref(sink);
    gst_object_unref(user);
    gst_object_unref(bus);
    gst_object_unref(pipeline);
    return output;
}

// 计时排除生成音源和日志，反复创建实例，模拟十分钟连续处理量。
void benchmark() {
    const auto input = tone(1000, 2500, .8);
    Pcm pcm = input;
    double microseconds = 0;
    for (int session = 0; session < 20; ++session) {
        Guard guard("capture");
        for (int second = 0; second < 30; ++second) {
            pcm = input;
            const auto start = std::chrono::steady_clock::now();
            guard.process(pcm.data(), pcm.size());
            const auto elapsed = std::chrono::steady_clock::now() - start;
            microseconds += std::chrono::duration<double, std::micro>(elapsed).count();
            check(guard.reading().triggers == 1 && guard.reading().gain == 0, "持续静音");
        }
    }
    std::cout << "mean_us_per_10ms=" << microseconds / 60000 << '\n';
}

// 执行合成信号和旁路回归。
int main() {
    gst_init(nullptr, nullptr);
    normal_inputs();
    for (int hz : {1000, 2500, 4000}) trigger(tone(1000, hz, .04, 60), false, hz);
    trigger(tone(1000, 2500, .8), true, 2500);
    trigger(tone(1000, 1000, .8, 0, 60), true, 1000);
    auto clipped = tone(1000, 2500, .8);
    for (auto& sample : clipped) sample = std::clamp(int(sample) * 4, -32768, 32767);
    Guard saturated("capture");
    saturated.process(clipped.data(), clipped.size());
    check(saturated.reading().state == State::mute, "削波强单音");
    recovery();
    recovery_regressions();
    const auto bypass = volume_output(false, 1);
    check(bypass == volume_output(false, 1, false), "旁路逐样本比较");
    check(peak(bypass, 0, 10) > 26000, "关闭保护");
    for (double volume : {.2, .5, 1.}) {
        const auto output = volume_output(true, volume);
        const double expected = peak(bypass, 0, 10) * volume * .03162278;
        check(std::abs(peak(output, 0, 10) - expected) < 3, "用户音量与保护增益");
    }
    benchmark();
    std::cout << "PASS\n";
}
