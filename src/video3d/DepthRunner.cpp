// SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
// SPDX-License-Identifier: Apache-2.0
#include "video3d/DepthRunner.hpp"

#include <QLoggingCategory>

#include <algorithm>
#include <cmath>

Q_LOGGING_CATEGORY(lcVideo3d, "rifthome.video3d")

namespace RiftHome::Video3d
{

QSize modelInputSize(int width, int height, int longSide)
{
    longSide = std::clamp(longSide / 14 * 14, kModelShortSideMin, kModelLongSide);
    if (width <= 0 || height <= 0) {
        return {longSide, longSide};
    }
    const auto side = [longSide](double pixels) {
        const int patches = int(std::lround(pixels / 14.0));
        return std::clamp(patches * 14, kModelShortSideMin, longSide);
    };
    if (width >= height) {
        return {longSide, side(double(longSide) * height / width)};
    }
    return {side(double(longSide) * width / height), longSide};
}

void prepareInput(const uint8_t *rgba, int width, int height, int stride, QSize size, std::vector<float> &planes)
{
    const int w = size.width();
    const int h = size.height();
    planes.resize(size_t(3) * w * h);
    if (!rgba || width <= 0 || height <= 0 || w <= 0 || h <= 0) {
        std::fill(planes.begin(), planes.end(), 0.0f);
        return;
    }
    constexpr float mean[3] = {0.485f, 0.456f, 0.406f};
    constexpr float deviation[3] = {0.229f, 0.224f, 0.225f};
    float scale[3];
    float offset[3];
    for (int c = 0; c < 3; ++c) {
        scale[c] = 1.0f / (255.0f * deviation[c]);
        offset[c] = -mean[c] / deviation[c];
    }
    const size_t plane = size_t(w) * h;
    if (width == w && height == h) {
        // The model's size already (the GPU's probe makes it so): normalised as it is.
        for (int y = 0; y < h; ++y) {
            const uint8_t *row = rgba + size_t(y) * stride;
            float *r = &planes[size_t(y) * w];
            float *g = r + plane;
            float *b = g + plane;
            for (int x = 0; x < w; ++x) {
                r[x] = row[x * 4] * scale[0] + offset[0];
                g[x] = row[x * 4 + 1] * scale[1] + offset[1];
                b[x] = row[x * 4 + 2] * scale[2] + offset[2];
            }
        }
        return;
    }
    const float sx = float(width) / float(w);
    const float sy = float(height) / float(h);
    for (int y = 0; y < h; ++y) {
        // Pixel centres: the source point under this one's centre, between its four neighbours.
        const float fy = std::clamp((y + 0.5f) * sy - 0.5f, 0.0f, float(height - 1));
        const int y0 = int(fy);
        const int y1 = std::min(y0 + 1, height - 1);
        const float ty = fy - y0;
        const uint8_t *row0 = rgba + size_t(y0) * stride;
        const uint8_t *row1 = rgba + size_t(y1) * stride;
        for (int x = 0; x < w; ++x) {
            const float fx = std::clamp((x + 0.5f) * sx - 0.5f, 0.0f, float(width - 1));
            const int x0 = int(fx);
            const int x1 = std::min(x0 + 1, width - 1);
            const float tx = fx - x0;
            for (int c = 0; c < 3; ++c) {
                const float top = row0[x0 * 4 + c] + (row0[x1 * 4 + c] - row0[x0 * 4 + c]) * tx;
                const float bottom = row1[x0 * 4 + c] + (row1[x1 * 4 + c] - row1[x0 * 4 + c]) * tx;
                planes[c * plane + size_t(y) * w + x] = (top + (bottom - top) * ty) * scale[c] + offset[c];
            }
        }
    }
}

std::unique_ptr<DepthRunner> DepthRunner::create(Runtime runtime, const QString &modelPath, const QString &cacheDir, const QString &cardPci,
                                                 QString *error)
{
    switch (runtime) {
    case Runtime::TensorRt:
        return createTensorRtRunner(modelPath, cacheDir, cardPci, error);
    case Runtime::OpenVino:
        return createOpenVinoRunner(modelPath, cacheDir + QStringLiteral("/openvino"), cardPci, error);
    case Runtime::OnnxRuntime:
        break;
    }
    return createOnnxRuntimeRunner(modelPath, cardPci, error);
}

} // namespace RiftHome::Video3d
