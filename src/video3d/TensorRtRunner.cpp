// SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
// SPDX-License-Identifier: Apache-2.0
#include "video3d/DepthRunner.hpp"

#include <NvInfer.h>
#include <NvOnnxParser.h>

#include <QCryptographicHash>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QLoggingCategory>
#include <QRegularExpression>
#include <QSaveFile>
#include <qfloat16.h>

#include <dlfcn.h>
#include <link.h>

#include <algorithm>
#include <cstring>

Q_DECLARE_LOGGING_CATEGORY(lcVideo3d)

namespace RiftHome::Video3d
{

namespace
{

//! The CUDA driver's API (libcuda.so.1, part of NVIDIA's driver): the card, its memory and a stream for TensorRT.
struct Cuda {
    using Result = int;
    using Device = int;
    using Context = struct CUctx_st *;
    using Pointer = unsigned long long;
    using Stream = cudaStream_t; // CUstream: the same handle
    Result (*init)(unsigned) = nullptr;
    Result (*deviceGet)(Device *, int) = nullptr;
    Result (*deviceGetName)(char *, int, Device) = nullptr;
    Result (*primaryRetain)(Context *, Device) = nullptr;
    Result (*primarySetFlags)(Device, unsigned) = nullptr; //!< (optional)
    Result (*primaryRelease)(Device) = nullptr;
    Result (*setCurrent)(Context) = nullptr;
    Result (*memAlloc)(Pointer *, size_t) = nullptr;
    Result (*memFree)(Pointer) = nullptr;
    Result (*memAllocHost)(void **, size_t) = nullptr;
    Result (*memFreeHost)(void *) = nullptr;
    Result (*copyToDevice)(Pointer, const void *, size_t, Stream) = nullptr;
    Result (*copyToHost)(void *, Pointer, size_t, Stream) = nullptr;
    Result (*priorityRange)(int *, int *) = nullptr;
    Result (*streamCreate)(Stream *, unsigned, int) = nullptr;
    Result (*streamSynchronize)(Stream) = nullptr;
    Result (*streamDestroy)(Stream) = nullptr;
    Result (*errorString)(Result, const char **) = nullptr;

    bool load(QString *error)
    {
        void *library = dlopen("libcuda.so.1", RTLD_NOW | RTLD_LOCAL);
        if (!library) {
            *error = QStringLiteral("NVIDIA's driver library (libcuda.so.1) is not there.");
            return false;
        }
        bool all = true;
        const auto get = [&](auto &function, const char *name) {
            function = reinterpret_cast<std::remove_reference_t<decltype(function)>>(dlsym(library, name));
            all = all && function;
        };
        get(init, "cuInit");
        get(deviceGet, "cuDeviceGet");
        get(deviceGetName, "cuDeviceGetName");
        get(primaryRetain, "cuDevicePrimaryCtxRetain");
        primarySetFlags = reinterpret_cast<decltype(primarySetFlags)>(dlsym(library, "cuDevicePrimaryCtxSetFlags_v2"));
        get(primaryRelease, "cuDevicePrimaryCtxRelease_v2");
        get(setCurrent, "cuCtxSetCurrent");
        get(memAlloc, "cuMemAlloc_v2");
        get(memFree, "cuMemFree_v2");
        get(memAllocHost, "cuMemAllocHost_v2");
        get(memFreeHost, "cuMemFreeHost");
        get(copyToDevice, "cuMemcpyHtoDAsync_v2");
        get(copyToHost, "cuMemcpyDtoHAsync_v2");
        get(priorityRange, "cuCtxGetStreamPriorityRange");
        get(streamCreate, "cuStreamCreateWithPriority");
        get(streamSynchronize, "cuStreamSynchronize");
        get(streamDestroy, "cuStreamDestroy_v2");
        get(errorString, "cuGetErrorString");
        if (!all) {
            *error = QStringLiteral("NVIDIA's driver library (libcuda.so.1) is too old.");
        }
        return all;
    }

    bool ok(Result result, QString *error, const char *what) const
    {
        if (result == 0) {
            return true;
        }
        const char *text = nullptr;
        errorString(result, &text);
        *error = QStringLiteral("CUDA, %1: %2").arg(QLatin1String(what), text ? QString::fromUtf8(text) : QString::number(result));
        return false;
    }
};

//! CU_CTX_SCHED_BLOCKING_SYNC: waiting for the card's work, the thread sleeps (CUDA's default spins a CPU core at full
//! speed the whole time the model runs: the CPU busy, the cards looking idle).
constexpr unsigned kBlockingSync = 0x04;

class Logger : public nvinfer1::ILogger
{
public:
    void log(Severity severity, const char *message) noexcept override
    {
        if (severity <= Severity::kWARNING) {
            qCWarning(lcVideo3d).noquote() << "TensorRT:" << message;
        }
    }
};

//! TensorRT's objects, deleted as TensorRT 10 and later want (delete, not destroy()).
template<typename T>
struct Deleter {
    void operator()(T *object) const
    {
        delete object;
    }
};
template<typename T>
using Owned = std::unique_ptr<T, Deleter<T>>;

class TensorRtRunner : public DepthRunner
{
public:
    ~TensorRtRunner() override
    {
        if (m_cudaContext) {
            m_cuda.setCurrent(m_cudaContext); // TensorRT's objects free their memory on the card in it
        }
        m_context.reset();
        m_engine.reset();
        m_runtime.reset();
        if (m_cudaContext) {
            for (Cuda::Pointer buffer : {m_input, m_output}) {
                if (buffer) {
                    m_cuda.memFree(buffer);
                }
            }
            for (const Unread &unread : m_unread) {
                if (unread.buffer) {
                    m_cuda.memFree(unread.buffer);
                }
            }
            for (void *buffer : {m_hostInput, m_hostOutput}) {
                if (buffer) {
                    m_cuda.memFreeHost(buffer);
                }
            }
            if (m_stream) {
                m_cuda.streamDestroy(m_stream);
            }
            m_cuda.primaryRelease(m_device);
        }
    }

    bool init(const QString &modelPath, const QString &cacheDir, const QString &cardPci, QString *error)
    {
        // The card: CUDA's device at that PCI address (its own order is the fastest first, not the system's).
        const int ordinal = cudaOrdinal(cardPci);
        if (ordinal < 0) {
            *error = QStringLiteral("CUDA does not see the card at %1.").arg(cardPci);
            return false;
        }
        if (!m_cuda.load(error) || !m_cuda.ok(m_cuda.init(0), error, "starting") || !m_cuda.ok(m_cuda.deviceGet(&m_device, ordinal), error, "the card")
            || (m_cuda.primarySetFlags && (m_cuda.primarySetFlags(m_device, kBlockingSync), false))
            || !m_cuda.ok(m_cuda.primaryRetain(&m_cudaContext, m_device), error, "the card's context")
            || !m_cuda.ok(m_cuda.setCurrent(m_cudaContext), error, "the card's context")) {
            return false;
        }
        char gpu[256] = {};
        m_cuda.deviceGetName(gpu, sizeof gpu - 1, m_device);
        m_gpu = QString::fromUtf8(gpu);
        // TensorRT 11's libraries (the headers Rift Home is built with): older majors differ in their interfaces.
        void *nvinfer = dlopen("libnvinfer.so.11", RTLD_NOW | RTLD_LOCAL);
        void *parserLibrary = nvinfer ? dlopen("libnvonnxparser.so.11", RTLD_NOW | RTLD_LOCAL) : nullptr;
        if (!nvinfer || !parserLibrary) {
            *error = QStringLiteral("TensorRT 11 is not installed (its libnvinfer and libnvonnxparser).");
            return false;
        }
        using Version = int32_t (*)();
        using Create = void *(*)(void *, int32_t);
        using CreateParser = void *(*)(void *, void *, int);
        const auto libraryVersion = reinterpret_cast<Version>(dlsym(nvinfer, "getInferLibVersion"));
        const auto createRuntime = reinterpret_cast<Create>(dlsym(nvinfer, "createInferRuntime_INTERNAL"));
        const auto createBuilder = reinterpret_cast<Create>(dlsym(nvinfer, "createInferBuilder_INTERNAL"));
        const auto createParser = reinterpret_cast<CreateParser>(dlsym(parserLibrary, "createNvOnnxParser_INTERNAL"));
        if (!libraryVersion || !createRuntime || !createBuilder || !createParser) {
            *error = QStringLiteral("This TensorRT's libraries are not TensorRT 11's.");
            return false;
        }
        const int32_t version = libraryVersion();
        m_version = QStringLiteral("%1.%2").arg(version / 10000).arg(version / 100 % 100);
        if (version / 10000 != NV_TENSORRT_MAJOR) {
            *error = QStringLiteral("TensorRT %1 is installed; 3D video needs TensorRT %2.").arg(m_version).arg(NV_TENSORRT_MAJOR);
            return false;
        }
        m_runtime.reset(static_cast<nvinfer1::IRuntime *>(createRuntime(&m_logger, NV_TENSORRT_VERSION)));
        if (!m_runtime) {
            *error = QStringLiteral("TensorRT %1 did not start (it may be older than 11.5).").arg(m_version);
            return false;
        }
        // The engine for this model, this TensorRT and this card: built the first time, kept.
        QFile model(modelPath);
        if (!model.open(QIODevice::ReadOnly)) {
            *error = QStringLiteral("The model is not there: %1").arg(modelPath);
            return false;
        }
        QCryptographicHash hash(QCryptographicHash::Sha256);
        hash.addData(&model);
        const QString card = QString(m_gpu).replace(QRegularExpression(QStringLiteral("[^A-Za-z0-9]+")), QStringLiteral("-"));
        const QString modelName = QFileInfo(modelPath).completeBaseName() == QLatin1String("model") ? QFileInfo(modelPath).absoluteDir().dirName()
                                                                                                  : QFileInfo(modelPath).completeBaseName();
        const QString enginePath = QDir(cacheDir).filePath(QStringLiteral("%1-%2-trt%3-%4.engine")
                                                                .arg(modelName, QString::fromLatin1(hash.result().toHex().left(12)))
                                                                .arg(version)
                                                                .arg(card));
        QByteArray engine;
        if (QFile cached(enginePath); cached.open(QIODevice::ReadOnly)) {
            engine = cached.readAll();
            m_engine.reset(m_runtime->deserializeCudaEngine(engine.constData(), size_t(engine.size())));
            if (!m_engine) {
                qCWarning(lcVideo3d).noquote() << "3D video: the kept TensorRT engine did not load, built again:" << enginePath;
            }
        }
        if (!m_engine) {
            // Its builder's libraries, which TensorRT loads by their file names: on the system's library path (installs
            // outside it, registered with ldconfig, find TensorRT but not these).
            if (const QString missing = builderLibraryMissing(nvinfer); !missing.isEmpty()) {
                *error = QStringLiteral("TensorRT's builder libraries are not on the system's library path (%1): link them into /usr/lib, or "
                                        "install TensorRT from a package.")
                             .arg(missing);
                return false;
            }
            qCInfo(lcVideo3d).noquote() << "3D video: TensorRT" << m_version << "prepares the model for" << m_gpu << "(once, about a minute)";
            QElapsedTimer timer;
            timer.start();
            engine = build(modelPath, createBuilder, createParser, error);
            if (engine.isEmpty()) {
                return false;
            }
            qCInfo(lcVideo3d).noquote() << "3D video: TensorRT engine built in" << timer.elapsed() / 1000 << "s, kept as" << enginePath;
            QDir().mkpath(cacheDir);
            QSaveFile file(enginePath);
            if (!file.open(QIODevice::WriteOnly) || file.write(engine) != engine.size() || !file.commit()) {
                qCWarning(lcVideo3d).noquote() << "3D video: could not keep the TensorRT engine:" << enginePath;
            }
            m_engine.reset(m_runtime->deserializeCudaEngine(engine.constData(), size_t(engine.size())));
            if (!m_engine) {
                *error = QStringLiteral("TensorRT could not load the engine it built.");
                return false;
            }
        }
        m_context.reset(m_engine->createExecutionContext());
        if (!m_context) {
            *error = QStringLiteral("TensorRT could not start the model.");
            return false;
        }
        // Its depth: the output named so (Depth Anything 3 gives more: each its own buffer, unread), else its first.
        std::vector<std::string> outputs;
        for (int32_t i = 0; i < m_engine->getNbIOTensors(); ++i) {
            const char *name = m_engine->getIOTensorName(i);
            if (m_engine->getTensorIOMode(name) == nvinfer1::TensorIOMode::kINPUT) {
                m_inputName = name;
            } else {
                outputs.emplace_back(name);
            }
        }
        for (const std::string &output : outputs) {
            if (output == "predicted_depth" || m_outputName.empty()) {
                m_outputName = output;
            }
        }
        for (const std::string &output : outputs) {
            if (output != m_outputName) {
                m_unread.push_back({output, 0, 0});
            }
        }
        if (m_inputName.empty() || m_outputName.empty()) {
            *error = QStringLiteral("The model is not a depth model this can use.");
            return false;
        }
        m_inputHalf = m_engine->getTensorDataType(m_inputName.c_str()) == nvinfer1::DataType::kHALF;
        m_inputRank = m_engine->getTensorShape(m_inputName.c_str()).nbDims;
        m_outputHalf = m_engine->getTensorDataType(m_outputName.c_str()) == nvinfer1::DataType::kHALF;
        // Its buffers, for the largest picture it takes; a stream below everything else's priority (the headset's
        // frames first).
        const size_t pixels = size_t(kModelLongSide) * kModelLongSide;
        m_inputBytes = 3 * pixels * (m_inputHalf ? 2 : 4);
        m_outputBytes = pixels * (m_outputHalf ? 2 : 4);
        int least = 0;
        int greatest = 0;
        m_cuda.priorityRange(&least, &greatest);
        return m_cuda.ok(m_cuda.memAlloc(&m_input, m_inputBytes), error, "its memory") && m_cuda.ok(m_cuda.memAlloc(&m_output, m_outputBytes), error, "its memory")
            && m_cuda.ok(m_cuda.memAllocHost(&m_hostInput, m_inputBytes), error, "its memory")
            && m_cuda.ok(m_cuda.memAllocHost(&m_hostOutput, m_outputBytes), error, "its memory")
            && m_cuda.ok(m_cuda.streamCreate(&m_stream, 1 /* non-blocking */, least), error, "its stream");
    }

    bool run(const std::vector<float> &planes, QSize size, std::vector<float> &depth, QString *error) override
    {
        const size_t pixels = size_t(size.width()) * size.height();
        if (planes.size() != 3 * pixels || size.width() > kModelLongSide || size.height() > kModelLongSide || size.width() < kModelShortSideMin
            || size.height() < kModelShortSideMin) {
            *error = QStringLiteral("The picture is not a size the model takes.");
            return false;
        }
        m_cuda.setCurrent(m_cudaContext); // this thread's
        if (!m_context->setInputShape(m_inputName.c_str(), pictureDims(m_inputRank, size.height(), size.width()))) {
            *error = QStringLiteral("TensorRT does not take a %1x%2 picture.").arg(size.width()).arg(size.height());
            return false;
        }
        const nvinfer1::Dims out = m_context->getTensorShape(m_outputName.c_str());
        if (out.nbDims < 2 || out.d[out.nbDims - 1] != size.width() || out.d[out.nbDims - 2] != size.height()) {
            *error = QStringLiteral("The model's depth is not the picture's size.");
            return false;
        }
        // The other outputs: somewhere to go, as big as this picture's need.
        for (Unread &unread : m_unread) {
            const nvinfer1::Dims dims = m_context->getTensorShape(unread.name.c_str());
            size_t bytes = elementBytes(m_engine->getTensorDataType(unread.name.c_str()));
            for (int32_t i = 0; i < dims.nbDims; ++i) {
                bytes *= size_t(std::max<int64_t>(dims.d[i], 1));
            }
            if (bytes > unread.bytes) {
                if (unread.buffer) {
                    m_cuda.memFree(unread.buffer);
                    unread.buffer = 0;
                }
                if (!m_cuda.ok(m_cuda.memAlloc(&unread.buffer, bytes), error, "its memory")) {
                    unread.bytes = 0;
                    return false;
                }
                unread.bytes = bytes;
            }
            m_context->setTensorAddress(unread.name.c_str(), reinterpret_cast<void *>(unread.buffer));
        }
        const size_t inBytes = 3 * pixels * (m_inputHalf ? 2 : 4);
        const size_t outBytes = pixels * (m_outputHalf ? 2 : 4);
        if (m_inputHalf) {
            qFloatToFloat16(static_cast<qfloat16 *>(m_hostInput), planes.data(), qsizetype(3 * pixels));
        } else {
            std::memcpy(m_hostInput, planes.data(), inBytes);
        }
        m_context->setTensorAddress(m_inputName.c_str(), reinterpret_cast<void *>(m_input));
        m_context->setTensorAddress(m_outputName.c_str(), reinterpret_cast<void *>(m_output));
        if (!m_cuda.ok(m_cuda.copyToDevice(m_input, m_hostInput, inBytes, m_stream), error, "the picture to the card")) {
            return false;
        }
        if (!m_context->enqueueV3(m_stream)) {
            *error = QStringLiteral("TensorRT did not run the model.");
            return false;
        }
        if (!m_cuda.ok(m_cuda.copyToHost(m_hostOutput, m_output, outBytes, m_stream), error, "the depth from the card")
            || !m_cuda.ok(m_cuda.streamSynchronize(m_stream), error, "the model")) {
            return false;
        }
        depth.resize(pixels);
        if (m_outputHalf) {
            qFloatFromFloat16(depth.data(), static_cast<const qfloat16 *>(m_hostOutput), qsizetype(pixels));
        } else {
            std::memcpy(depth.data(), m_hostOutput, outBytes);
        }
        return true;
    }

    QString name() const override
    {
        return QStringLiteral("TensorRT %1 on %2").arg(m_version, m_gpu);
    }

private:
    //! A picture's shape for the model: 1 x 3 x h x w, or (a model for several views at once) 1 x 1 x 3 x h x w.
    static nvinfer1::Dims pictureDims(int32_t rank, int32_t height, int32_t width)
    {
        nvinfer1::Dims dims{};
        dims.nbDims = rank == 5 ? 5 : 4;
        int32_t i = 0;
        dims.d[i++] = 1;
        if (rank == 5) {
            dims.d[i++] = 1;
        }
        dims.d[i++] = 3;
        dims.d[i++] = height;
        dims.d[i++] = width;
        return dims;
    }

    //! A builder library beside @p nvinfer (libnvinfer_builder_resource_*) that cannot be loaded by its file name; empty:
    //! none (or none there to tell by).
    static QString builderLibraryMissing(void *nvinfer)
    {
        const link_map *map = nullptr;
        if (dlinfo(nvinfer, RTLD_DI_LINKMAP, &map) != 0 || !map || !map->l_name || !*map->l_name) {
            return {};
        }
        const QDir dir = QFileInfo(QString::fromLocal8Bit(map->l_name)).absoluteDir();
        for (const QString &name : dir.entryList({QStringLiteral("libnvinfer_builder_resource_*.so.*")}, QDir::Files)) {
            if (name.contains(QLatin1String("_win_"))) {
                continue; // Windows engines' (not built here)
            }
            void *handle = dlopen(name.toLocal8Bit().constData(), RTLD_LAZY | RTLD_LOCAL);
            if (!handle) {
                return name;
            }
            dlclose(handle);
        }
        return {};
    }

    //! The model's engine for this card: its depth for pictures from 140 to 518 pixels a side, tuned for 518 x 294
    //! (16:9 video). Its precision is the model's own (TensorRT 11: always as the model says).
    QByteArray build(const QString &modelPath, void *(*createBuilder)(void *, int32_t), void *(*createParser)(void *, void *, int), QString *error)
    {
        Owned<nvinfer1::IBuilder> builder(static_cast<nvinfer1::IBuilder *>(createBuilder(&m_logger, NV_TENSORRT_VERSION)));
        Owned<nvinfer1::INetworkDefinition> network(builder ? builder->createNetworkV2(0) : nullptr);
        Owned<nvonnxparser::IParser> parser(network ? static_cast<nvonnxparser::IParser *>(createParser(network.get(), &m_logger, NV_ONNX_PARSER_VERSION)) : nullptr);
        if (!parser) {
            *error = QStringLiteral("TensorRT could not start building (it may be older than 11.5).");
            return {};
        }
        if (!parser->parseFromFile(modelPath.toLocal8Bit().constData(), int(nvinfer1::ILogger::Severity::kWARNING))) {
            QStringList errors;
            for (int32_t i = 0; i < parser->getNbErrors(); ++i) {
                errors.append(QString::fromUtf8(parser->getError(i)->desc()));
            }
            *error = QStringLiteral("TensorRT could not read the model: %1").arg(errors.join(QStringLiteral("; ")));
            return {};
        }
        if (network->getNbInputs() != 1) {
            *error = QStringLiteral("The model is not a depth model this can use.");
            return {};
        }
        Owned<nvinfer1::IBuilderConfig> config(builder->createBuilderConfig());
        nvinfer1::IOptimizationProfile *profile = builder->createOptimizationProfile(); // the builder's
        const char *input = network->getInput(0)->getName();
        const int32_t rank = network->getInput(0)->getDimensions().nbDims; // 4, or 5 (views x channels x h x w: one view)
        profile->setDimensions(input, nvinfer1::OptProfileSelector::kMIN, pictureDims(rank, kModelShortSideMin, kModelShortSideMin));
        profile->setDimensions(input, nvinfer1::OptProfileSelector::kOPT, pictureDims(rank, 294, kModelLongSide));
        profile->setDimensions(input, nvinfer1::OptProfileSelector::kMAX, pictureDims(rank, kModelLongSide, kModelLongSide));
        config->addOptimizationProfile(profile);
        Owned<nvinfer1::IHostMemory> serialized(builder->buildSerializedNetwork(*network, *config));
        if (!serialized || serialized->size() == 0) {
            *error = QStringLiteral("TensorRT could not build the model for this card.");
            return {};
        }
        return QByteArray(static_cast<const char *>(serialized->data()), qsizetype(serialized->size()));
    }

    Cuda m_cuda;
    Cuda::Device m_device = 0;
    Cuda::Context m_cudaContext = nullptr;
    Cuda::Stream m_stream = nullptr;
    Cuda::Pointer m_input = 0;
    Cuda::Pointer m_output = 0;
    void *m_hostInput = nullptr;
    void *m_hostOutput = nullptr;
    size_t m_inputBytes = 0;
    size_t m_outputBytes = 0;
    Logger m_logger;
    Owned<nvinfer1::IRuntime> m_runtime;
    Owned<nvinfer1::ICudaEngine> m_engine;
    Owned<nvinfer1::IExecutionContext> m_context;
    std::string m_inputName;
    std::string m_outputName;
    //! An output not read (only the depth is), its buffer on the card.
    struct Unread {
        std::string name;
        Cuda::Pointer buffer = 0;
        size_t bytes = 0;
    };
    std::vector<Unread> m_unread;
    static size_t elementBytes(nvinfer1::DataType type)
    {
        switch (type) {
        case nvinfer1::DataType::kHALF:
        case nvinfer1::DataType::kBF16:
            return 2;
        case nvinfer1::DataType::kINT64:
            return 8;
        case nvinfer1::DataType::kBOOL:
        case nvinfer1::DataType::kINT8:
        case nvinfer1::DataType::kUINT8:
        case nvinfer1::DataType::kFP8:
            return 1;
        default:
            return 4;
        }
    }
    bool m_inputHalf = false;
    int32_t m_inputRank = 4;
    bool m_outputHalf = false;
    QString m_version;
    QString m_gpu;
};

} // namespace

std::unique_ptr<DepthRunner> createTensorRtRunner(const QString &modelPath, const QString &cacheDir, const QString &cardPci, QString *error)
{
    auto runner = std::make_unique<TensorRtRunner>();
    if (!runner->init(modelPath, cacheDir, cardPci, error)) {
        return nullptr;
    }
    return runner;
}

} // namespace RiftHome::Video3d
