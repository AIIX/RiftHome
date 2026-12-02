// SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "video3d/Video3d.hpp"

#include <QSize>
#include <QString>

#include <cstdint>
#include <memory>
#include <vector>

/*!
 * A depth model at work: a picture in, how near each part of it is out. On TensorRT (NVIDIA's, its engine built for
 * the card the first time) or ONNX Runtime (a graphics card provider it has, else the CPU), each loaded only when used
 * (dlopen): Rift Home needs neither to build or run.
 */
namespace RiftHome::Video3d
{

//! The picture's size for the model: its shape kept, the longer side 518 pixels, both sides multiples of 14 (the
//! model's patches), the shorter at least 140.
QSize modelInputSize(int width, int height);
constexpr int kModelLongSide = 518;
constexpr int kModelShortSideMin = 140;

/*!
 * @p rgba (8 bits a channel, @p stride bytes a row) resized to @p size (bilinear) as the model takes it: three planes
 * (red, green, blue), each value (v / 255 - mean) / deviation (ImageNet's, as the model was trained).
 */
void prepareInput(const uint8_t *rgba, int width, int height, int stride, QSize size, std::vector<float> &planes);

class DepthRunner
{
public:
    virtual ~DepthRunner() = default;

    /*!
     * @p runtime with the model at @p modelPath. TensorRT builds an engine for this card the first time (about a minute)
     * and keeps it in @p cacheDir for the next times. Slow: never on the frame loop. Null (and why in @p error) when it
     * cannot.
     */
    static std::unique_ptr<DepthRunner> create(Runtime runtime, const QString &modelPath, const QString &cacheDir, QString *error);

    /*!
     * The model on @p planes (prepareInput's, @p size: modelInputSize's): @p depth, @p size, the model's relative
     * nearness (larger: nearer; no unit). False (and why in @p error) when it failed.
     */
    virtual bool run(const std::vector<float> &planes, QSize size, std::vector<float> &depth, QString *error) = 0;

    //! What it runs on, for the log: "TensorRT 11.5 on NVIDIA GeForce RTX 5070 Ti", "ONNX Runtime 1.29 (CUDA)".
    virtual QString name() const = 0;
    //! It runs on the CPU (ONNX Runtime without a graphics card provider): far too slow for video.
    virtual bool onCpu() const
    {
        return false;
    }
};

std::unique_ptr<DepthRunner> createOnnxRuntimeRunner(const QString &modelPath, QString *error);
std::unique_ptr<DepthRunner> createTensorRtRunner(const QString &modelPath, const QString &cacheDir, QString *error);

} // namespace RiftHome::Video3d
