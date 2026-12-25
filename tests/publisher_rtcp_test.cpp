// 独立构造本机 ZLM 使用的 RTCP 报文，验证发布端只修正错误的 CNAME。
#include "../src/publisher_rtcp.h"
#include <cassert>

// 构造模拟网络字节序报文，经过与生产相同的探针后读取发送者标识。
static guint32 inspect(publisher_rtcp::ReceiverReport& state, guint8 type, guint32 sender,
                       guint32 source, bool compound = false) {
    guint8 bytes[44] = {};
    bytes[0] = 0x81;
    bytes[1] = type;
    guint size = 12;
    if (type == 201) size = 32;
    GST_WRITE_UINT16_BE(bytes + 2, size / 4 - 1);
    GST_WRITE_UINT32_BE(bytes + 4, sender);
    GST_WRITE_UINT32_BE(bytes + 8, source);
    if (compound) size += 12;
    GstBuffer* buffer = gst_buffer_new_allocate(nullptr, size, nullptr);
    gst_buffer_fill(buffer, 0, bytes, size);
    GstPadProbeInfo info{};
    info.data = buffer;
    gst_buffer_ref(buffer);
    assert(publisher_rtcp::inspect_packet(nullptr, &info, &state) == GST_PAD_PROBE_OK);
    gst_buffer_extract(buffer, 0, bytes, 12);
    assert(GST_READ_UINT32_BE(bytes + 4) == sender);
    gst_buffer_unref(buffer);
    gst_buffer_extract(GST_PAD_PROBE_INFO_BUFFER(&info), 0, bytes, 12);
    gst_buffer_unref(GST_PAD_PROBE_INFO_BUFFER(&info));
    return GST_READ_UINT32_BE(bytes + 4);
}

// 独立会话、正确报文、非相邻报文及复合报文必须互不干扰。
int main() {
    gst_init(nullptr, nullptr);
    publisher_rtcp::ReceiverReport video;
    publisher_rtcp::ReceiverReport audio;
    constexpr guint32 cname = 0x01017800;
    assert(inspect(video, 201, 42, 41) == 42);
    assert(inspect(audio, 202, 41, cname) == 41);
    assert(inspect(video, 202, 41, cname) == 42);
    assert(inspect(video, 202, 41, cname) == 41);
    inspect(video, 201, 42, 41);
    assert(inspect(video, 202, 42, cname) == 42);
    inspect(video, 201, 43, 41);
    assert(inspect(video, 202, 41, cname) == 41);
    inspect(video, 201, 42, 41);
    assert(inspect(video, 202, 41, cname, true) == 41);
    inspect(video, 201, 42, 41);
    inspect(video, 200, 42, 41);
    assert(inspect(video, 202, 41, cname) == 41);
}
