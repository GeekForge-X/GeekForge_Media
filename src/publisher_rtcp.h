// 本地 ZLM 发布兼容处理。仅校正与最近接收报告矛盾的单块 SDES。
#pragma once
#include <gst/gst.h>

namespace publisher_rtcp {

// 每条音视频会话独占，接收报告与后续 SDES 在同一输入 pad 上串行到达。
struct ReceiverReport {
    guint32 publisher = 0;
    guint32 receiver = 0;
    bool pending = false;
};

// 只识别实测的独立 RR 和独立 SDES。其他类型和复合报文保持原样。
static GstPadProbeReturn inspect_packet(GstPad*, GstPadProbeInfo* info, gpointer context) {
    auto& report = *static_cast<ReceiverReport*>(context);
    GstBuffer* buffer = GST_PAD_PROBE_INFO_BUFFER(info);
    guint8 header[12];
    const bool pending = report.pending;
    report.pending = false;
    if (gst_buffer_extract(buffer, 0, header, sizeof(header)) != sizeof(header)) {
        return GST_PAD_PROBE_OK;
    }
    const gsize size = (GST_READ_UINT16_BE(header + 2) + 1u) * 4u;
    // V=2，无填充，报告块或描述块数为 1。
    if (header[0] != 0x81 || size != gst_buffer_get_size(buffer)) {
        return GST_PAD_PROBE_OK;
    }
    const guint32 sender = GST_READ_UINT32_BE(header + 4);
    if (header[1] == 201 && size == 32) {
        report.publisher = GST_READ_UINT32_BE(header + 8);
        report.receiver = sender;
        report.pending = sender == report.publisher + 1u;
    } else if (pending && header[1] == 202 && header[8] == 1 && sender == report.publisher) {
        // ZLM fdaec26 的 CNAME 错用发布者标识，会让 rtpsession 误判本地 SSRC 碰撞。
        buffer = gst_buffer_make_writable(buffer);
        GST_PAD_PROBE_INFO_DATA(info) = buffer;
        if (!buffer) {
            return GST_PAD_PROBE_DROP;
        }
        GST_WRITE_UINT32_BE(header + 4, report.receiver);
        gst_buffer_fill(buffer, 4, header + 4, 4);
    }
    return GST_PAD_PROBE_OK;
}

// 随输入 pad 销毁状态，发布重启后不复用旧报告。
static void attach(GstElement*, GstPad* pad, gpointer) {
    if (!g_str_has_prefix(GST_PAD_NAME(pad), "recv_rtcp_sink_")) {
        return;
    }
    gst_pad_add_probe(pad, GST_PAD_PROBE_TYPE_BUFFER, inspect_packet, new ReceiverReport(),
                      [](gpointer context) { delete static_cast<ReceiverReport*>(context); });
}

// 仅监听发布端 rtpbin，不影响喊话接收。
static void on_manager(GstElement*, GstElement* manager, gpointer) {
    g_signal_connect(manager, "pad-added", G_CALLBACK(attach), nullptr);
}

}  // namespace publisher_rtcp
