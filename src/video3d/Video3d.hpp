// SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <QJsonObject>
#include <QString>
#include <QStringList>

#include <cstdint>
#include <optional>
#include <vector>

/*!
 * Video in 3D: a window's 2D video turned into a picture for each eye, from the depth a model sees in it (Settings ->
 * Display -> 3D setup: a runtime and a model; then each window's 3D toggle). No model comes with Rift Home: the user
 * downloads one of these, from its makers' own release.
 */
namespace RiftHome::Video3d
{

//! One file of a depth model's release.
struct ModelFile {
    QString name; //!< as kept (an ONNX file's weights beside it keep the name it gives them)
    QString url; //!< its release, pinned to one revision
    QString sha256; //!< a download is kept only when it matches
    qint64 bytes = 0;
};

//! A depth model the user can download (ONNX: TensorRT builds its engine from it on first use).
struct DepthModel {
    QString id; //!< settings' "video3d.model"
    QString name;
    std::vector<ModelFile> files; //!< the first the model (its ONNX file), the others its weights if kept beside it
    QString license;
    QString source; //!< where it comes from, as shown
    QString note; //!< what it is good for, as shown
    //! Its depth is a distance (larger: farther), not the nearness most give (larger: nearer).
    bool distance = false;
    qint64 bytes() const; //!< all its files
};

//! The models offered, in the order shown.
const std::vector<DepthModel> &depthModels();
const DepthModel *depthModel(const QString &id);

//! Where downloaded models are kept: $XDG_DATA_HOME/rift-home/models (~/.local/share/rift-home/models), each in a folder
//! of its own (its id).
QString modelsDir();
QString modelDir(const DepthModel &model);
//! Its ONNX file (the first of its files).
QString modelPath(const DepthModel &model);
//! Downloaded whole (each of its files there, its size).
bool modelDownloaded(const DepthModel &model);
//! The model whose ONNX file @p path is (null: none offered).
const DepthModel *depthModelAt(const QString &path);

enum class Runtime {
    TensorRt, //!< NVIDIA's TensorRT: NVIDIA graphics cards only
    OnnxRuntime, //!< ONNX Runtime: any graphics card its build has a provider for, else the CPU
    OpenVino, //!< Intel's OpenVINO: Intel graphics cards (Arc)
};
QString runtimeId(Runtime runtime); //!< "tensorrt", "onnxruntime", "openvino": settings' "video3d.runtime"
std::optional<Runtime> runtimeFromId(const QString &id);

/*!
 * The graphics card the depth model runs on (settings' "video3d.device"): the headset's (the default), or a second
 * dedicated card (GpuProfile::secondCard: never an integrated one), which leaves the headset's card to the frames.
 */
enum class DepthCard {
    Headset,
    Second,
};
QString depthCardId(DepthCard card); //!< "headset", "second"
DepthCard depthCardFromId(const QString &id); //!< anything else: the headset's
/*!
 * The runtime the depth model uses on a card of PCI vendor @p vendorId: the one chosen when it runs on that card
 * (TensorRT: NVIDIA's; ONNX Runtime: NVIDIA's through CUDA, AMD's through ROCm or MIGraphX, Intel's through OpenVINO,
 * as @p onnx's providers say; OpenVINO: Intel's), else the card's own: OpenVINO on an Intel card, TensorRT on an NVIDIA
 * one when @p tensorRt (installed), ONNX Runtime on others.
 */
Runtime runtimeForCard(Runtime chosen, uint32_t vendorId, const QStringList &onnxProviders, bool tensorRt = false);
//! @p runtime runs on a card of PCI vendor @p vendorId (as runtimeForCard says above).
bool runsOnCard(Runtime runtime, uint32_t vendorId, const QStringList &onnxProviders);

//! Whether a runtime can be used here, and why not.
struct RuntimeStatus {
    bool available = false;
    QString reason; //!< why not (empty when available)
    QString library; //!< the library found
    //! ONNX Runtime: its providers found next to it ("CUDA", "TensorRT", "ROCm", "MIGraphX", "OpenVINO"); none: the CPU.
    QStringList gpuProviders;
};

//! An NVIDIA graphics card with NVIDIA's driver (TensorRT needs both).
bool nvidiaGpu();
//! TensorRT here: an NVIDIA card, and TensorRT's libraries (its runtime and its ONNX parser).
RuntimeStatus tensorRtStatus();
//! ONNX Runtime here: its library, and which graphics providers it has.
RuntimeStatus onnxRuntimeStatus();
//! OpenVINO here: its C library (Intel's cards it runs on are found when it starts).
RuntimeStatus openVinoStatus();
RuntimeStatus runtimeStatus(Runtime runtime);

/*!
 * Set up: settings' "video3d" names a runtime that is available here and a model that is downloaded. Only then does a
 * window offer 3D.
 */
bool ready(const QJsonObject &video3d);

/*!
 * What settings' "video3d" still lacks before 2D video is made 3D (all empty when ready()), said for the user: @c title
 * names it ("No depth model selected", "No runtime selected", "OpenVINO is not available", a model not downloaded),
 * @c headset says what to do from the headset (where in Settings), @c setup what to do in Settings' 3D setup itself.
 */
struct SetupNeed {
    QString title;
    QString headset;
    QString setup;
};
SetupNeed setupNeed(const QJsonObject &video3d);

/*!
 * How deep a 2D video is made (settings' "video3d.depth": "low", "moderate", "high"; anything else: moderate, the
 * default): the parallax between its nearest and farthest things, a share of the picture's width (Parallax::strength).
 * Low 1.25 % (gentle), moderate 2 %, high 3 % (as strong as stereo converters go).
 */
float depthStrength(const QString &choice);

} // namespace RiftHome::Video3d
