#include "vision.h"
#include "yolov8.h"
#include "vision_decode.h"
#include "file_utils.h"
#include <gst/allocators/gstdmabuf.h>
#include <gst/video/video.h>
#include <algorithm>
#include <iomanip>
#include <memory>
#include <sstream>

namespace {
rknn_app_context_t model{};
bool use_cpu_resize = false;
bool reported_rga = false;
std::string algorithm;
std::vector<rknn_output> outputs;
std::vector<unsigned> output_sizes;
std::vector<std::vector<float>> output_storage;
vision::Tensors tensors;

// 三个尺度各有框、类别分数和可选的分数和，拒绝不兼容的布局。
bool compatible_model() {
    const auto& input = model.input_native_attrs[0];
    if (!model.is_quant || model.model_channel != 3 || model.model_width <= 0
        || model.model_height <= 0 || input.fmt != RKNN_TENSOR_NHWC
        || input.size_with_stride < 3ULL * model.model_width * model.model_height
        || (input.w_stride && input.w_stride != (unsigned)model.model_width)) return false;

    const unsigned group = model.io_num.n_output / 3;
    const unsigned classes = model.output_attrs[1].dims[1];
    const unsigned bins = model.output_attrs[0].dims[1];
    if (!classes || !bins || bins % 4 || bins > 256) return false;
    const unsigned channels[] = {bins, classes, 1};
    for (unsigned i = 0; i < model.io_num.n_output; ++i) {
        const auto& out = model.output_attrs[i];
        const auto& native = model.output_native_attrs[i];
        const auto& box = model.output_attrs[i - i % group];
        const auto* shape = out.dims;
        if (out.fmt != RKNN_TENSOR_NCHW || out.n_dims != 4 || shape[0] != 1
            || shape[1] != channels[i % group] || !shape[2] || !shape[3]
            || shape[2] != box.dims[2] || shape[3] != box.dims[3]
            || model.model_height % shape[2] || model.model_width % shape[3]
            || model.model_height / shape[2] != model.model_width / shape[3]
            || native.type != RKNN_TENSOR_INT8 || out.scale <= 0
            || native.n_elems < 1ULL * shape[1] * shape[2] * shape[3]
            || native.size_with_stride < native.n_elems) return false;
        if (native.fmt == RKNN_TENSOR_NC1HWC2) {
            const auto* layout = native.dims;
            if (native.n_dims != 5 || layout[0] != 1 || layout[2] != shape[2]
                || layout[3] != shape[3] || layout[1] * layout[4] < shape[1]) return false;
        } else if (native.fmt != RKNN_TENSOR_NCHW) {
            return false;
        }
    }
    return true;
}

// 新模型有混合数据类型，使用 RKNN 标准输出接口取得逻辑排列的 float 张量。
// 保留原检测模型的独立零拷贝输出路径，不让 13 路输出进入其固定数组。
using Shape = std::vector<unsigned>;
std::vector<Shape> expected_shapes() {
    if (algorithm == "retinaface") return {{1,4200,4}, {1,4200,2}, {1,4200,10}};
    if (algorithm == "yolov8_pose") {
        return {{1,65,80,80}, {1,65,40,40}, {1,65,20,20}, {1,17,3,8400}};
    }
    std::vector<Shape> shapes;
    for (unsigned grid : {80u, 40u, 20u}) {
        for (unsigned channels : {64u, 80u, 1u, 32u}) {
            shapes.push_back({1, channels, grid, grid});
        }
    }
    shapes.push_back({1,32,160,160});
    return shapes;
}

bool matches_shape(rknn_query_cmd query, unsigned index, const Shape& shape) {
    rknn_tensor_attr attr{};
    attr.index = index;
    if (rknn_query(model.rknn_ctx, query, &attr, sizeof(attr)) != RKNN_SUCC) return false;
    if (attr.n_dims != shape.size()) return false;
    if (std::equal(shape.begin(), shape.end(), attr.dims)) return true;
    return query == RKNN_QUERY_INPUT_ATTR && shape.size() == 4
        && attr.dims[0] == 1 && attr.dims[1] == 3
        && attr.dims[2] == shape[1] && attr.dims[3] == shape[2];
}

const char* load_additional_model(const MediaConfig& config) {
    std::string directory = config.models_directory + "/" + algorithm + "/";
    std::string filename = algorithm + ".rknn";
    unsigned side = 640;
    if (algorithm == "retinaface") {
        filename = "RetinaFace.rknn";
        side = 320;
    }
    char* bytes = nullptr;
    int length = read_data_from_file((directory + filename).c_str(), &bytes);
    if (!bytes || length <= 0) return "找不到视觉模型或无法读取";
    rknn_context context = 0;
    int result = rknn_init(&context, bytes, length, 0, nullptr);
    free(bytes);
    if (result != RKNN_SUCC) return "RKNN 模型加载失败，请检查运行库版本";
    model.rknn_ctx = context;
    auto shapes = expected_shapes();
    rknn_input_output_num count{};
    if (rknn_query(context, RKNN_QUERY_IN_OUT_NUM, &count, sizeof(count)) != RKNN_SUCC
        || count.n_input != 1 || count.n_output != shapes.size()
        || !matches_shape(RKNN_QUERY_INPUT_ATTR, 0, {1,side,side,3})) {
        return "模型输入尺寸或输出数量不匹配";
    }
    outputs.resize(shapes.size());
    output_storage.resize(shapes.size());
    tensors.resize(shapes.size());
    for (unsigned i = 0; i < shapes.size(); ++i) {
        if (!matches_shape(RKNN_QUERY_OUTPUT_ATTR, i, shapes[i])) {
            g_printerr("%s output %u shape mismatch\n", algorithm.c_str(), i);
            return "模型输出排列不匹配";
        }
        unsigned size = sizeof(float);
        for (unsigned dim : shapes[i]) size *= dim;
        output_sizes.push_back(size);
        output_storage[i].resize(size / sizeof(float));
    }
    if (algorithm == "yolov8_seg"
        && init_post_process((directory + "coco_80_labels_list.txt").c_str(), 80)) {
        return "请检查分割模型的 80 行标签";
    }
    model.model_width = side;
    model.model_height = side;
    model.confidence = config.detection_confidence;
    // 复用原有 RGA 目标内存。标准输出由 rknn_outputs_release 单独管理。
    model.io_num.n_input = 1;
    model.input_mems[0] = rknn_create_mem(context, side * side * 3);
    if (!model.input_mems[0] || !model.input_mems[0]->virt_addr) return "视觉输入内存分配失败";
    return "";
}

const char* start(const MediaConfig& config) {
    algorithm = config.vision_model;
    if (algorithm != "yolov8") return load_additional_model(config);
    if (init_yolov8_model(config.model_path.c_str(), &model)) return "模型加载失败";
    if (!compatible_model()) return "模型张量格式不兼容";
    model.confidence = config.detection_confidence;
    if (init_post_process(config.labels_path.c_str(), model.output_attrs[1].dims[1])) {
        return "请检查标签文件、UTF-8 编码和类别数";
    }
    return "";
}

void stop() {
    release_yolov8_model(&model);
    model = {};
    outputs.clear();
    output_sizes.clear();
    output_storage.clear();
    tensors.clear();
    use_cpu_resize = false;
    reported_rga = false;
    deinit_post_process();
}

// RGA 完成前持有样本，使用实际 UV 平面偏移处理 1080 行对齐。
bool prepare(GstSample* sample, image_buffer_t& image, letterbox_t& padding) {
    GstVideoInfo info{};
    auto* buffer = gst_sample_get_buffer(sample);
    auto* caps = gst_sample_get_caps(sample);
    if (!buffer || !caps || !gst_video_info_from_caps(&info, caps)
        || GST_VIDEO_INFO_FORMAT(&info) != GST_VIDEO_FORMAT_NV12
        || gst_buffer_n_memory(buffer) != 1) return false;
    auto* memory = gst_buffer_peek_memory(buffer, 0);
    auto* meta = gst_buffer_get_video_meta(buffer);
    image.width = info.width;
    image.height = info.height;
    image.width_stride = info.stride[0];
    gsize offset = info.offset[1];
    if (meta) {
        image.width_stride = meta->stride[0];
        offset = meta->offset[1];
        if (meta->offset[0] || meta->stride[1] != image.width_stride) return false;
    }
    if (image.width_stride < image.width || offset % image.width_stride) return false;
    image.height_stride = offset / image.width_stride;
    if (image.height_stride < image.height
        || offset + image.width_stride * image.height / 2 > memory->size) return false;
    image.format = IMAGE_FORMAT_YUV420SP_NV12;
    // RGA 被驱动拒绝时立即重试同一帧，本次开启期间不再逐帧触发驱动报错。
    if (!use_cpu_resize) {
        if (gst_is_dmabuf_memory(memory) && memory->offset == 0) {
            image.fd = gst_dmabuf_memory_get_fd(memory);
            if (image.fd >= 0 && prepare_yolov8_input(&model, &image, &padding) == 0) {
                if (!reported_rga) {
                    g_printerr("%s preprocess: RGA DMA-BUF OK\n", algorithm.c_str());
                    reported_rga = true;
                }
                return true;
            }
        }
        use_cpu_resize = true;
        g_printerr("%s preprocess: CPU fallback, inference: NPU\n", algorithm.c_str());
    }
    GstMapInfo map{};
    if (!gst_buffer_map(buffer, &map, GST_MAP_READ)) {
        g_printerr("Vision cannot map NV12 buffer\n");
        return false;
    }
    if (map.size < offset + image.width_stride * image.height / 2) {
        gst_buffer_unmap(buffer, &map);
        return false;
    }
    image.fd = -1;
    image.virt_addr = map.data;
    bool prepared = prepare_yolov8_input(&model, &image, &padding) == 0;
    gst_buffer_unmap(buffer, &map);
    return prepared;
}

// 输出空间统一为原始视频像素。跳过完全在补边内的框，以保持掩膜编号与结果顺序一致。
void serialize_objects(std::vector<vision::Object>& objects, const vision::Tensors& tensors,
                       const image_buffer_t& image, const letterbox_t& padding, std::string& payload) {
    auto x = [&](float value) {
        return std::clamp(int((value - padding.x_pad) / padding.scale), 0, image.width);
    };
    auto y = [&](float value) {
        return std::clamp(int((value - padding.y_pad) / padding.scale), 0, image.height);
    };
    objects.erase(std::remove_if(objects.begin(), objects.end(), [&](const auto& box) {
        return x(box.left) >= x(box.right) || y(box.top) >= y(box.bottom);
    }), objects.end());

    std::ostringstream json;
    json << ",\"frame_width\":" << image.width << ",\"frame_height\":" << image.height
         << ",\"results\":[";
    for (size_t i = 0; i < objects.size(); ++i) {
        const auto& box = objects[i];
        const char* label = "人体";
        if (algorithm == "retinaface") label = "人脸";
        if (algorithm == "yolov8_seg") label = class_name(box.category);
        if (i) json << ',';
        json << "{\"cls\":" << std::quoted(label) << ",\"conf\":" << std::clamp(box.score, 0.f, 1.f)
             << ",\"left\":" << x(box.left) << ",\"top\":" << y(box.top)
             << ",\"right\":" << x(box.right) << ",\"bottom\":" << y(box.bottom)
             << ",\"points\":[";
        for (size_t j = 0; j < box.points.size(); ++j) {
            const auto& point = box.points[j];
            if (j) json << ',';
            json << '[' << x(point.x) << ',' << y(point.y) << ','
                 << std::clamp(point.score, 0.f, 1.f) << ']';
        }
        json << "]}";
    }
    json << ']';
    if (algorithm == "yolov8_seg" && !objects.empty()) {
        // 720p 和 1080p 均为 16:9，在 160x160 原型上只发送中间 90 行。
        int top = padding.y_pad / 4;
        auto mask = vision::instance_mask(objects, tensors[12], top, 160 - 2*top);
        gchar* encoded = g_base64_encode(mask.data(), mask.size());
        json << ",\"mask\":\"" << encoded << '"';
        g_free(encoded);
    }
    payload = json.str();
}

const char* infer_additional(const image_buffer_t& image, const letterbox_t& padding,
                             std::string& payload, VisionTiming& timing) {
    rknn_input input{};
    input.type = RKNN_TENSOR_UINT8;
    input.fmt = RKNN_TENSOR_NHWC;
    input.size = model.model_width * model.model_height * 3;
    input.buf = model.input_mems[0]->virt_addr;
    if (rknn_inputs_set(model.rknn_ctx, 1, &input) != RKNN_SUCC) return "RKNN 输入失败";
    timing.record(timing.input);
    if (rknn_run(model.rknn_ctx, nullptr) != RKNN_SUCC) return "RKNN 推理失败";
    timing.record(timing.run);
    for (unsigned i = 0; i < outputs.size(); ++i) {
        outputs[i] = {};
        outputs[i].index = i;
        outputs[i].want_float = 1;
        if (!output_storage.empty()) {
            outputs[i].is_prealloc = 1;
            outputs[i].buf = output_storage[i].data();
            outputs[i].size = output_sizes[i];
        }
    }
    if (rknn_outputs_get(model.rknn_ctx, outputs.size(), outputs.data(), nullptr) != RKNN_SUCC) {
        // 部分运行库可能拒绝预分配的浮点输出。丢弃该帧，下帧恢复原分配方式。
        if (!output_storage.empty()) {
            g_printerr("%s: preallocated outputs rejected, using runtime buffers\n", algorithm.c_str());
            output_storage.clear();
            return "";
        }
        return "无法读取模型输出";
    }
    struct ReleaseOutputs {
        ~ReleaseOutputs() { rknn_outputs_release(model.rknn_ctx, outputs.size(), outputs.data()); }
    } release;
    for (unsigned i = 0; i < outputs.size(); ++i) {
        if (!outputs[i].buf || outputs[i].size < output_sizes[i]) return "输出张量长度错误";
        tensors[i] = static_cast<const float*>(outputs[i].buf);
    }
    timing.record(timing.output);
    std::vector<vision::Object> objects;
    if (algorithm == "retinaface") {
        objects = vision::decode_faces(tensors, model.confidence);
    } else if (algorithm == "yolov8_pose") {
        objects = vision::decode_people(tensors, model.confidence);
    } else {
        objects = vision::decode_segments(tensors, model.confidence);
    }
    serialize_objects(objects, tensors, image, padding, payload);
    return "";
}

const char* detect(GstAppSink* sink, std::string& payload, VisionTiming& timing) {
    auto release = [](GstSample* sample) { gst_sample_unref(sample); };
    std::unique_ptr<GstSample, decltype(release)> sample(
        gst_app_sink_try_pull_sample(sink, 100 * GST_MSECOND), release);
    timing.record(timing.wait);
    if (!sample) return "";
    image_buffer_t image{};
    letterbox_t padding{};
    if (!prepare(sample.get(), image, padding)) return "NV12 图像预处理失败";
    sample.reset();
    timing.record(timing.prepare);
    if (algorithm != "yolov8") return infer_additional(image, padding, payload, timing);
    object_detect_result_list results{};
    if (run_yolov8_inference(&model, &padding, &results, timing)) return "RKNN 推理失败";

    std::ostringstream json;
    json << ",\"frame_width\":" << image.width << ",\"frame_height\":" << image.height
         << ",\"results\":[";
    for (int i = 0; i < results.count; ++i) {
        const auto& result = results.results[i];
        if (i) json << ',';
        json << "{\"cls\":" << std::quoted(class_name(result.cls_id))
             << ",\"conf\":" << std::clamp(result.prop, 0.f, 1.f)
             << ",\"left\":" << result.box.left << ",\"top\":" << result.box.top
             << ",\"right\":" << result.box.right << ",\"bottom\":" << result.box.bottom << '}';
    }
    payload = json.str() + "]";
    return "";
}
}

extern "C" const VisionApi* vision_api_v2() {
    static const VisionApi api{start, detect, stop};
    return &api;
}
