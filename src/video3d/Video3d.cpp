// SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
// SPDX-License-Identifier: Apache-2.0
#include "video3d/Video3d.hpp"

#include <QDir>
#include <QFileInfo>
#include <QStandardPaths>

#include <dlfcn.h>
#include <link.h>

#include <algorithm>

namespace RiftHome::Video3d
{

qint64 DepthModel::bytes() const
{
    qint64 total = 0;
    for (const ModelFile &file : files) {
        total += file.bytes;
    }
    return total;
}

namespace
{

ModelFile onHuggingFace(const char *repo, const char *revision, const char *path, const char *name, const char *sha256, qint64 bytes)
{
    return {QLatin1String(name), QStringLiteral("https://huggingface.co/%1/resolve/%2/%3").arg(QLatin1String(repo), QLatin1String(revision), QLatin1String(path)),
            QLatin1String(sha256), bytes};
}

} // namespace

const std::vector<DepthModel> &depthModels()
{
    static const std::vector<DepthModel> models{
        {QStringLiteral("distill-any-depth-base"),
         QStringLiteral("Distill Any Depth Base"),
         {onHuggingFace("Ko033/distill-any-depth-base-onnx", "7ca2c05fd248d13fcb537698c44d3e7792f01868", "onnx/model_fp16.onnx", "model.onnx",
                        "b256a4a1fd016ad9c67b335f2dd0fc0835f0912c1dea608058237be1d88d621e", 196847178)},
         QStringLiteral("MIT"),
         QStringLiteral("Distill Any Depth (Ko033 on Hugging Face)"),
         QStringLiteral("Recommended: clean edges and good depth, a little more work than Small."),
         false},
        {QStringLiteral("depth-anything-v2-small"),
         QStringLiteral("Depth Anything V2 Small"),
         {onHuggingFace("onnx-community/depth-anything-v2-small", "4472b7362082ad9968fee890ca0f1e5aca36b93d", "onnx/model_fp16.onnx", "model.onnx",
                        "2df6223f206b5164e21f664ace61dabeb9bb6a49b8b5a3e00510b4807d0f5b04", 49642442)},
         QStringLiteral("Apache-2.0"),
         QStringLiteral("Depth Anything V2 (onnx-community on Hugging Face)"),
         QStringLiteral("Small and fast, for slower graphics cards."),
         false},
        {QStringLiteral("distill-any-depth-small"),
         QStringLiteral("Distill Any Depth Small"),
         {onHuggingFace("open-noodle/distill-any-depth-small", "27f1d11ab96b74db0bcd7bf622dc93f978a58055", "depth/model.onnx", "model.onnx",
                        "4d5099890a147bb4fd78eac10dc464eabc64504bd65cb8a3f2e4ef72964978d0", 100949951)},
         QStringLiteral("MIT"),
         QStringLiteral("Distill Any Depth (open-noodle on Hugging Face)"),
         QStringLiteral("Small, trained to give sharper edges than Depth Anything V2."),
         false},
        {QStringLiteral("depth-anything-v2-base"),
         QStringLiteral("Depth Anything V2 Base"),
         {onHuggingFace("onnx-community/depth-anything-v2-base", "dd4557d492cd7b563738ac8d9ccff9094620983c", "onnx/model_fp16.onnx", "model.onnx",
                        "822e6c12f36cd46753dcf229ce87199310533de2d533a527756b8ef30a76d158", 194570657)},
         QStringLiteral("CC-BY-NC-4.0 (not for commercial use)"),
         QStringLiteral("Depth Anything V2 (onnx-community on Hugging Face)"),
         QStringLiteral("Base: more detail than Small, a little more work."),
         false},
    };
    return models;
}

const DepthModel *depthModel(const QString &id)
{
    for (const DepthModel &model : depthModels()) {
        if (model.id == id) {
            return &model;
        }
    }
    return nullptr;
}

QString modelsDir()
{
    return QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation) + QStringLiteral("/rift-home/models");
}

QString modelDir(const DepthModel &model)
{
    return modelsDir() + QLatin1Char('/') + model.id;
}

QString modelPath(const DepthModel &model)
{
    return modelDir(model) + QLatin1Char('/') + (model.files.empty() ? QStringLiteral("model.onnx") : model.files.front().name);
}

bool modelDownloaded(const DepthModel &model)
{
    if (model.files.empty()) {
        return false;
    }
    for (const ModelFile &file : model.files) {
        const QFileInfo info(modelDir(model) + QLatin1Char('/') + file.name);
        if (!info.isFile() || info.size() != file.bytes) {
            return false;
        }
    }
    return true;
}

const DepthModel *depthModelAt(const QString &path)
{
    const QString id = QFileInfo(path).absoluteDir().dirName();
    const DepthModel *model = depthModel(id);
    return model && QFileInfo(modelPath(*model)).absoluteFilePath() == QFileInfo(path).absoluteFilePath() ? model : nullptr;
}

QString runtimeId(Runtime runtime)
{
    return runtime == Runtime::TensorRt ? QStringLiteral("tensorrt") : runtime == Runtime::OpenVino ? QStringLiteral("openvino") : QStringLiteral("onnxruntime");
}

std::optional<Runtime> runtimeFromId(const QString &id)
{
    if (id == QLatin1String("tensorrt")) {
        return Runtime::TensorRt;
    }
    if (id == QLatin1String("onnxruntime")) {
        return Runtime::OnnxRuntime;
    }
    if (id == QLatin1String("openvino")) {
        return Runtime::OpenVino;
    }
    return std::nullopt;
}

QString depthCardId(DepthCard card)
{
    return card == DepthCard::Second ? QStringLiteral("second") : QStringLiteral("headset");
}

DepthCard depthCardFromId(const QString &id)
{
    return id == QLatin1String("second") ? DepthCard::Second : DepthCard::Headset;
}

bool runsOnCard(Runtime runtime, uint32_t vendorId, const QStringList &onnxProviders)
{
    constexpr uint32_t kNvidia = 0x10de, kAmd = 0x1002, kIntel = 0x8086;
    const auto onnxRuns = [&](std::initializer_list<const char *> providers) {
        return std::any_of(providers.begin(), providers.end(), [&](const char *p) {
            return onnxProviders.contains(QLatin1String(p));
        });
    };
    switch (runtime) {
    case Runtime::TensorRt:
        return vendorId == kNvidia;
    case Runtime::OnnxRuntime:
        return (vendorId == kNvidia && onnxRuns({"CUDA", "TensorRT"})) || (vendorId == kAmd && onnxRuns({"ROCm", "MIGraphX"}))
            || (vendorId == kIntel && onnxRuns({"OpenVINO"}));
    case Runtime::OpenVino:
        return vendorId == kIntel;
    }
    return false;
}

Runtime runtimeForCard(Runtime chosen, uint32_t vendorId, const QStringList &onnxProviders, bool tensorRt)
{
    constexpr uint32_t kNvidia = 0x10de, kIntel = 0x8086;
    if (runsOnCard(chosen, vendorId, onnxProviders)) {
        return chosen;
    }
    return vendorId == kIntel ? Runtime::OpenVino : vendorId == kNvidia && tensorRt ? Runtime::TensorRt : Runtime::OnnxRuntime;
}

namespace
{

//! The first of @p names that loads (kept loaded: only looked at), its path; none: empty.
QString findLibrary(std::initializer_list<const char *> names)
{
    for (const char *name : names) {
        if (void *handle = dlopen(name, RTLD_LAZY | RTLD_LOCAL)) {
            const link_map *map = nullptr;
            const QString path = dlinfo(handle, RTLD_DI_LINKMAP, &map) == 0 && map && map->l_name && *map->l_name ? QString::fromLocal8Bit(map->l_name)
                                                                                                            : QString::fromLatin1(name);
            return path;
        }
    }
    return {};
}

} // namespace

bool nvidiaGpu()
{
    return QFileInfo::exists(QStringLiteral("/proc/driver/nvidia/version"));
}

RuntimeStatus tensorRtStatus()
{
    RuntimeStatus status;
    if (!nvidiaGpu()) {
        status.reason = QStringLiteral("Needs an NVIDIA graphics card with NVIDIA's driver.");
        return status;
    }
    // TensorRT 11 (Rift Home is built with its headers: other majors' interfaces differ).
    status.library = findLibrary({"libnvinfer.so.11"});
    const QString parser = status.library.isEmpty() ? QString() : findLibrary({"libnvonnxparser.so.11"});
    if (status.library.isEmpty() || parser.isEmpty()) {
        status.reason = !status.library.isEmpty() || !findLibrary({"libnvinfer.so.10", "libnvinfer.so"}).isEmpty()
            ? QStringLiteral("Needs TensorRT 11 with its ONNX parser (libnvinfer.so.11, libnvonnxparser.so.11).")
            : QStringLiteral("TensorRT is not installed (its libnvinfer and libnvonnxparser).");
        return status;
    }
    status.available = true;
    return status;
}

RuntimeStatus onnxRuntimeStatus()
{
    RuntimeStatus status;
    status.library = findLibrary({"libonnxruntime.so.1", "libonnxruntime.so"});
    if (status.library.isEmpty()) {
        status.reason = QStringLiteral("ONNX Runtime is not installed (its libonnxruntime).");
        return status;
    }
    status.available = true;
    // Its graphics providers are libraries of their own beside it.
    const QDir dir = QFileInfo(status.library).absoluteDir();
    const std::pair<const char *, const char *> providers[] = {{"libonnxruntime_providers_tensorrt.so", "TensorRT"},
                                                               {"libonnxruntime_providers_cuda.so", "CUDA"},
                                                               {"libonnxruntime_providers_rocm.so", "ROCm"},
                                                               {"libonnxruntime_providers_migraphx.so", "MIGraphX"},
                                                               {"libonnxruntime_providers_openvino.so", "OpenVINO"}};
    for (const auto &[file, name] : providers) {
        if (dir.exists(QLatin1String(file))) {
            status.gpuProviders.append(QLatin1String(name));
        }
    }
    return status;
}

RuntimeStatus openVinoStatus()
{
    RuntimeStatus status;
    QStringList names{QStringLiteral("libopenvino_c.so")};
    for (const char *dir : {"/usr/lib", "/usr/lib64", "/usr/lib/x86_64-linux-gnu", "/usr/local/lib", "/opt/intel/openvino/runtime/lib/intel64"}) {
        for (const QString &file : QDir(QString::fromLatin1(dir)).entryList({QStringLiteral("libopenvino_c.so.*")}, QDir::Files, QDir::Name | QDir::Reversed)) {
            names << QString::fromLatin1(dir) + QLatin1Char('/') + file;
        }
    }
    for (const QString &name : names) {
        status.library = findLibrary({name.toLocal8Bit().constData()});
        if (!status.library.isEmpty()) {
            status.available = true;
            return status;
        }
    }
    status.reason = QStringLiteral("OpenVINO is not installed (its libopenvino_c).");
    return status;
}

RuntimeStatus runtimeStatus(Runtime runtime)
{
    return runtime == Runtime::TensorRt ? tensorRtStatus() : runtime == Runtime::OpenVino ? openVinoStatus() : onnxRuntimeStatus();
}

float depthStrength(const QString &choice)
{
    return choice == QLatin1String("low") ? 0.0125f : choice == QLatin1String("high") ? 0.03f : 0.02f;
}

bool ready(const QJsonObject &video3d)
{
    const std::optional<Runtime> runtime = runtimeFromId(video3d.value(QStringLiteral("runtime")).toString());
    const DepthModel *model = depthModel(video3d.value(QStringLiteral("model")).toString());
    return runtime && model && modelDownloaded(*model) && runtimeStatus(*runtime).available;
}

SetupNeed setupNeed(const QJsonObject &video3d)
{
    if (ready(video3d)) {
        return {};
    }
    const QString where = QStringLiteral("Settings, Display & Room, 3D setup");
    const DepthModel *model = depthModel(video3d.value(QStringLiteral("model")).toString());
    const bool modelReady = model && modelDownloaded(*model);
    const bool anyDownloaded = std::any_of(depthModels().begin(), depthModels().end(), [](const DepthModel &m) {
        return modelDownloaded(m);
    });
    // The model's step, as said after the runtime's (or alone).
    const QString useModel = anyDownloaded ? QStringLiteral("press Use on a downloaded depth model") : QStringLiteral("download a depth model and press Use");
    const std::optional<Runtime> runtime = runtimeFromId(video3d.value(QStringLiteral("runtime")).toString());
    const RuntimeStatus status = runtime ? runtimeStatus(*runtime) : RuntimeStatus{};
    if (!runtime || !status.available) {
        if (!tensorRtStatus().available && !onnxRuntimeStatus().available && !openVinoStatus().available) {
            return {QStringLiteral("No 3D runtime installed"),
                    QStringLiteral("Install ONNX Runtime (any graphics card), TensorRT (NVIDIA) or OpenVINO (Intel Arc), then choose it and a "
                                   "depth model in %1.").arg(where),
                    QStringLiteral("Install ONNX Runtime (any graphics card), TensorRT on an NVIDIA card or OpenVINO on an Intel Arc card, "
                                   "then open this again.")};
        }
        if (!runtime) {
            if (modelReady) {
                return {QStringLiteral("No runtime selected"), QStringLiteral("Open %1 and choose a runtime.").arg(where), QStringLiteral("Choose a runtime.")};
            }
            return {QStringLiteral("No runtime or depth model selected"),
                    QStringLiteral("Open %1, choose a runtime, then %2.").arg(where, useModel),
                    QStringLiteral("Choose a runtime, then %1.").arg(useModel)};
        }
        const QString name = *runtime == Runtime::TensorRt ? QStringLiteral("TensorRT") : *runtime == Runtime::OpenVino ? QStringLiteral("OpenVINO")
                                                                                                                        : QStringLiteral("ONNX Runtime");
        const QString reason = status.reason.isEmpty() ? QString() : status.reason + QLatin1Char(' ');
        const QString then = modelReady ? QString() : QStringLiteral(", then %1").arg(useModel);
        return {QStringLiteral("%1 is not available").arg(name),
                QStringLiteral("%1Choose another runtime in %2%3.").arg(reason, where, then),
                QStringLiteral("%1Choose another runtime%2.").arg(reason, then)};
    }
    if (model) { // chosen, not downloaded (deleted since)
        return {QStringLiteral("%1 is not downloaded").arg(model->name),
                QStringLiteral("Open %1 and download it, or press Use on another depth model.").arg(where),
                QStringLiteral("Download it, or press Use on another depth model.")};
    }
    return {QStringLiteral("No depth model selected"), QStringLiteral("Open %1 and %2.").arg(where, useModel),
            useModel.left(1).toUpper() + useModel.mid(1) + QLatin1Char('.')};
}

} // namespace RiftHome::Video3d
