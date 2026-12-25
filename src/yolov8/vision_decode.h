#pragma once

#include <array>
#include <vector>

namespace vision {
struct Point {
    float x, y, score;
};

// 坐标保留在模型输入空间，序列化时统一去除补边。
struct Object {
    float left, top, right, bottom, score;
    int category = 0;
    std::vector<Point> points;
    std::array<float, 32> coefficients{};
};

using Tensors = std::vector<const float*>;
std::vector<Object> decode_faces(const Tensors& tensors, float threshold);
std::vector<Object> decode_people(const Tensors& tensors, float threshold);
std::vector<Object> decode_segments(const Tensors& tensors, float threshold);
std::vector<unsigned char> instance_mask(const std::vector<Object>& objects, const float* prototype,
                                         int top, int height);
}
