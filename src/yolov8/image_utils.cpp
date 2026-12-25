#include "image_utils.h"
#include "common.h"

#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <rga.h>
#include <im2d.h>
#ifndef USE_MODEL_ZOO_RGA
#include <drmrga.h>
#endif

static int get_rga_format(image_format_t format) {
    if (format == IMAGE_FORMAT_RGB888) return RK_FORMAT_RGB_888;
    if (format == IMAGE_FORMAT_RGBA8888) return RK_FORMAT_RGBA_8888;
    if (format == IMAGE_FORMAT_YUV420SP_NV12) return RK_FORMAT_YCbCr_420_SP;
    if (format == IMAGE_FORMAT_YUV420SP_NV21) return RK_FORMAT_YCrCb_420_SP;
    return -1;
}

int get_image_size(image_buffer_t* image) {
    if (image == NULL) return 0;
    if (image->format == IMAGE_FORMAT_GRAY8) return image->width * image->height;
    if (image->format == IMAGE_FORMAT_RGB888) return image->width * image->height * 3;
    if (image->format == IMAGE_FORMAT_RGBA8888) return image->width * image->height * 4;
    if (image->format == IMAGE_FORMAT_YUV420SP_NV12 || image->format == IMAGE_FORMAT_YUV420SP_NV21)
        return image->width * image->height * 3 / 2;
    return 0;
}

// CPU 只转换缩放后的有效像素。UV 平面从对齐后的高度开始，不能用可见高度。
static unsigned char clip_rgb(int channel) {
    if (channel < 0) return 0;
    if (channel > 255) return 255;
    return static_cast<unsigned char>(channel);
}

static int resize_nv12_cpu(const image_buffer_t& source, image_buffer_t& target,
                           int left, int top, int width, int height) {
    if (!source.virt_addr || source.format != IMAGE_FORMAT_YUV420SP_NV12
        || target.format != IMAGE_FORMAT_RGB888 || source.width % 2 || source.height % 2
        || source.width_stride < source.width || source.height_stride < source.height) return -1;

    const int stride = source.width_stride;
    const auto* chroma = source.virt_addr + stride * source.height_stride;
    for (int y = 0; y < height; ++y) {
        const int row = (2 * y + 1) * source.height / (2 * height);
        const auto* luma = source.virt_addr + row * stride;
        const auto* uv = chroma + (row / 2) * stride;
        auto* rgb = target.virt_addr + ((top + y) * target.width + left) * 3;
        for (int x = 0; x < width; ++x) {
            const int column = (2 * x + 1) * source.width / (2 * width);
            const int pair = column & ~1;
            // BT.601 视频范围，NV12 的色度顺序为 U、V。
            const int brightness = 298 * (luma[column] - 16) + 128;
            const int u = uv[pair] - 128;
            const int v = uv[pair + 1] - 128;
            *rgb++ = clip_rgb((brightness + 409 * v) >> 8);
            *rgb++ = clip_rgb((brightness - 100 * u - 208 * v) >> 8);
            *rgb++ = clip_rgb((brightness + 516 * u) >> 8);
        }
    }
    return 0;
}

int convert_image_with_letterbox(image_buffer_t* src_image,
                                 image_buffer_t* dst_image,
                                 letterbox_t* letterbox,
                                 char color) {
    if (src_image == NULL || dst_image == NULL) return -1;

    int src_width = src_image->width;
    int src_height = src_image->height;
    int dst_width = dst_image->width;
    int dst_height = dst_image->height;
    int src_width_stride = src_image->width_stride > 0 ? src_image->width_stride : src_width;
    int src_height_stride = src_image->height_stride > 0 ? src_image->height_stride : src_height;
    int dst_width_stride = dst_image->width_stride > 0 ? dst_image->width_stride : dst_width;
    int dst_height_stride = dst_image->height_stride > 0 ? dst_image->height_stride : dst_height;

    float scale_width = (float)dst_width / src_width;
    float scale_height = static_cast<float>(dst_height) / src_height;
    float scale = scale_width;
    int resize_width = dst_width;
    int resize_height = dst_height;
    int left_offset = 0;
    int top_offset = 0;

    if (scale_width < scale_height) {
        scale = scale_width;
        resize_height = (int)(src_height * scale);
        top_offset = (dst_height - resize_height) / 2;
    } else {
        scale = scale_height;
        resize_width = (int)(src_width * scale);
        left_offset = (dst_width - resize_width) / 2;
    }

    if (resize_width % 4 != 0) resize_width -= resize_width % 4;
    if (resize_height % 2 != 0) resize_height -= resize_height % 2;

    if (letterbox != NULL) {
        letterbox->scale = scale;
        letterbox->x_pad = left_offset;
        letterbox->y_pad = top_offset;
    }

    if (!dst_image->virt_addr || dst_width_stride != dst_width || dst_height_stride != dst_height
        || resize_width <= 0 || resize_height <= 0) return -1;
    // 16:9 输入会写满中间的 RGB 行，只填充上下留白。左右有补边时沿用整帧填充。
    if (dst_image->format == IMAGE_FORMAT_RGB888 && resize_width == dst_width && left_offset == 0) {
        const size_t row_bytes = static_cast<size_t>(dst_width) * 3;
        const int bottom = top_offset + resize_height;
        memset(dst_image->virt_addr, color, top_offset * row_bytes);
        if (bottom < dst_height) {
            memset(dst_image->virt_addr + bottom * row_bytes, color, (dst_height - bottom) * row_bytes);
        }
    } else {
        memset(dst_image->virt_addr, color, get_image_size(dst_image));
    }
    if (src_image->fd < 0) {
        return resize_nv12_cpu(*src_image, *dst_image, left_offset, top_offset,
                               resize_width, resize_height);
    }

    int src_format = get_rga_format(src_image->format);
    int dst_format = get_rga_format(dst_image->format);
    if (src_format < 0 || dst_format < 0) return -1;

    // 避免旧版 RGA 混用 MPP 的 DMA-BUF 与 RKNN 的虚拟地址。
    if (dst_image->fd < 0) return -1;
    rga_buffer_t source = wrapbuffer_fd(src_image->fd, src_width, src_height,
                                        src_format, src_width_stride, src_height_stride);
    rga_buffer_t target = wrapbuffer_fd(dst_image->fd, dst_width, dst_height,
                                        dst_format, dst_width_stride, dst_height_stride);
    rga_buffer_t pattern{};

    im_rect source_rect = {0, 0, src_width, src_height};
    im_rect target_rect = {left_offset, top_offset, resize_width, resize_height};
    IM_STATUS status = improcess(source,
                                 target,
                                 pattern,
                                 source_rect,
                                 target_rect,
                                 im_rect{0, 0, 0, 0},
                                 0);
    if (status <= 0) {
        fprintf(stderr, "RGA letterbox failed: %s\n", imStrError(status));
        return -1;
    }
    return 0;
}
