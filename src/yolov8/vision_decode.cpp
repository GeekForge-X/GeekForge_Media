#include "vision_decode.h"
#include <algorithm>
#include <cmath>

namespace vision {
// 按类别抑制重叠框，先保留得分高的目标。点集和掩膜系数随框一起排序。
static std::vector<Object> suppress(std::vector<Object>& candidates, float overlap, size_t limit) {
    std::sort(candidates.begin(), candidates.end(), [](const Object& a, const Object& b) {
        return a.score > b.score;
    });
    std::vector<Object> kept;
    for (auto& box : candidates) {
        bool duplicate = false;
        for (const auto& other : kept) {
            if (other.category != box.category) continue;
            float w = std::min(box.right, other.right) - std::max(box.left, other.left);
            float h = std::min(box.bottom, other.bottom) - std::max(box.top, other.top);
            if (w <= 0 || h <= 0) continue;
            float area = (box.right - box.left) * (box.bottom - box.top)
                       + (other.right - other.left) * (other.bottom - other.top);
            if (w * h > overlap * (area - w * h)) {
                duplicate = true;
                break;
            }
        }
        if (!duplicate) kept.push_back(std::move(box));
        if (kept.size() == limit) break;
    }
    return kept;
}

// RetinaFace 320 的三个尺度，每个网格两个先验框，共 4200 个。
std::vector<Object> decode_faces(const Tensors& tensors, float threshold) {
    std::vector<Object> faces;
    int index = 0;
    for (int stride : {8, 16, 32}) {
        for (int y = 0; y < 320; y += stride) {
            for (int x = 0; x < 320; x += stride) {
                for (int side : {stride * stride / 4, stride * stride / 2}) {
                    int i = index++;
                    float score = tensors[1][2*i + 1];
                    if (score < threshold) continue;
                    const float* loc = tensors[0] + 4*i;
                    float cx = x + stride * 0.5f;
                    float cy = y + stride * 0.5f;
                    float bx = cx + loc[0] * side * 0.1f;
                    float by = cy + loc[1] * side * 0.1f;
                    float dx = side * 0.5f * std::exp(loc[2] * 0.2f);
                    float dy = side * 0.5f * std::exp(loc[3] * 0.2f);
                    Object face{bx-dx, by-dy, bx+dx, by+dy, score};
                    for (int j = 0; j < 5; ++j) {
                        const float* point = tensors[2] + i*10 + j*2;
                        face.points.push_back({cx + point[0]*side*0.1f, cy + point[1]*side*0.1f, 1});
                    }
                    faces.push_back(std::move(face));
                }
            }
        }
    }
    return suppress(faces, 0.4f, 128);
}

// Pose 和 Seg 共享四条边各 16 个位置的 DFL 解码。
static Object decode_box(const float* boxes, int grid, int cell, float score) {
    const int plane = grid * grid;
    const int stride = 640 / grid;
    float distances[4]{};
    for (int edge = 0; edge < 4; ++edge) {
        const float* logits = boxes + cell + edge * 16 * plane;
        float peak = logits[0];
        for (int bin = 1; bin < 16; ++bin) peak = std::max(peak, logits[bin*plane]);
        float total = 0, weighted = 0;
        for (int bin = 0; bin < 16; ++bin) {
            float weight = std::exp(logits[bin*plane] - peak);
            total += weight;
            weighted += bin * weight;
        }
        distances[edge] = weighted / total * stride;
    }
    float cx = (cell % grid + 0.5f) * stride;
    float cy = (cell / grid + 0.5f) * stride;
    return {cx-distances[0], cy-distances[1], cx+distances[2], cy+distances[3], score};
}

std::vector<Object> decode_people(const Tensors& tensors, float threshold) {
    std::vector<Object> people;
    // 将阈值换算到 logit 空间，每帧只计算一次。留出舍入余量，临界点仍走原始比较。
    const float lower = threshold - 1.e-6f;
    float cutoff = -INFINITY;
    if (lower > 0 && lower < 1) cutoff = std::log(lower / (1.f - lower));
    int base = 0;
    for (int branch = 0; branch < 3; ++branch) {
        int grid = 80 >> branch;
        int plane = grid * grid;
        for (int cell = 0; cell < plane; ++cell) {
            float logit = tensors[branch][64*plane + cell];
            if (logit < cutoff) continue;
            float score = 1.f / (1.f + std::exp(-logit));
            if (score < threshold) continue;
            Object person = decode_box(tensors[branch], grid, cell, score);
            for (int joint = 0; joint < 17; ++joint) {
                const float* point = tensors[3] + joint * 3 * 8400 + base + cell;
                person.points.push_back({point[0], point[8400], point[16800]});
            }
            people.push_back(std::move(person));
        }
        base += plane;
    }
    // 限制单个 UDP 数据报内的关键点总数。
    return suppress(people, 0.45f, 64);
}

std::vector<Object> decode_segments(const Tensors& tensors, float threshold) {
    std::vector<Object> segments;
    for (int branch = 0; branch < 3; ++branch) {
        int grid = 80 >> branch;
        int plane = grid * grid;
        int offset = branch * 4;
        for (int cell = 0; cell < plane; ++cell) {
            if (tensors[offset+2][cell] < threshold) continue;
            const float* scores = tensors[offset+1] + cell;
            int category = 0;
            for (int c = 1; c < 80; ++c) {
                if (scores[c*plane] > scores[category*plane]) category = c;
            }
            float score = scores[category*plane];
            if (score < threshold) continue;
            Object box = decode_box(tensors[offset], grid, cell, score);
            box.category = category;
            for (int c = 0; c < 32; ++c) {
                box.coefficients[c] = tensors[offset+3][c*plane + cell];
            }
            segments.push_back(box);
        }
    }
    return suppress(segments, 0.45f, 64);
}

// 在 160x160 原型上仅计算框内区域，去掉上下补边。重叠像素优先归高分实例。
std::vector<unsigned char> instance_mask(const std::vector<Object>& objects, const float* prototype,
                                         int top, int height) {
    std::vector<unsigned char> pixels(160 * height);
    for (size_t i = 0; i < objects.size(); ++i) {
        const auto& box = objects[i];
        int left = std::clamp(int(box.left / 4), 0, 160);
        int right = std::clamp(int(std::ceil(box.right / 4)), 0, 160);
        int first = std::clamp(int(box.top / 4), top, top + height);
        int end = std::clamp(int(std::ceil(box.bottom / 4)), top, top + height);
        for (int y = first; y < end; ++y) {
            float row[160]{};
            for (int channel = 0; channel < 32; ++channel) {
                const float* values = prototype + channel*160*160 + y*160;
                for (int x = left; x < right; ++x) row[x] += box.coefficients[channel] * values[x];
            }
            for (int x = left; x < right; ++x) {
                auto& pixel = pixels[(y-top)*160 + x];
                if (!pixel && row[x] > 0) pixel = static_cast<unsigned char>(i + 1);
            }
        }
    }
    return pixels;
}
}
