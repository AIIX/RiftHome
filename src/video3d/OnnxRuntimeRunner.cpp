// SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
// SPDX-License-Identifier: Apache-2.0
#include "video3d/DepthRunner.hpp"

#include <onnxruntime_c_api.h>

#include <QLoggingCategory>
#include <QThread>
#include <qfloat16.h>

#include <dlfcn.h>

#include <algorithm>
#include <cstdint>
#include <string>

Q_DECLARE_LOGGING_CATEGORY(lcVideo3d)

namespace RiftHome::Video3d
{

namespace
{

//! ONNX Runtime 1.17's C API: nothing newer is used, so any ONNX Runtime from 1.17 on works.
constexpr uint32_t kApiVersion = 17;

//! ONNX Runtime's API, from its library (loaded once, kept: it has state of its own until the process ends).
const OrtApi *loadApi(QString *version, QString *error)
{
    static void *library = nullptr;
    if (!library) {
        for (const char *name : {"libonnxruntime.so.1", "libonnxruntime.so"}) {
            if ((library = dlopen(name, RTLD_NOW | RTLD_LOCAL))) {
                break;
            }
        }
    }
    if (!library) {
        *error = QStringLiteral("ONNX Runtime is not installed (its libonnxruntime).");
        return nullptr;
    }
    using GetApiBase = const OrtApiBase *(*)();
    const auto getApiBase = reinterpret_cast<GetApiBase>(dlsym(library, "OrtGetApiBase"));
    const OrtApiBase *base = getApiBase ? getApiBase() : nullptr;
    const OrtApi *api = base ? base->GetApi(kApiVersion) : nullptr;
    *version = base ? QString::fromUtf8(base->GetVersionString()) : QString();
    if (!api) {
        *error = QStringLiteral("This ONNX Runtime (%1) is too old: 3D video needs 1.17 or newer.").arg(version->isEmpty() ? QStringLiteral("?") : *version);
    }
    return api;
}

class OnnxRuntimeRunner : public DepthRunner
{
public:
    ~OnnxRuntimeRunner() override
    {
        if (!m_api) {
            return;
        }
        if (m_session) {
            m_api->ReleaseSession(m_session);
        }
        if (m_memory) {
            m_api->ReleaseMemoryInfo(m_memory);
        }
        if (m_env) {
            m_api->ReleaseEnv(m_env);
        }
    }

    bool init(const QString &modelPath, const QString &cardPci, QString *error)
    {
        m_cardPci = cardPci;
        m_api = loadApi(&m_version, error);
        if (!m_api || !ok(m_api->CreateEnv(ORT_LOGGING_LEVEL_WARNING, "rift-home-3d", &m_env), error, "its environment")
            || !ok(m_api->CreateCpuMemoryInfo(OrtArenaAllocator, OrtMemTypeDefault, &m_memory), error, "its memory")) {
            return false;
        }
        // The graphics card's provider, the first that loads (each a library beside ONNX Runtime's, needing its
        // vendor's libraries); none: the CPU.
        const QStringList found = onnxRuntimeStatus().gpuProviders;
        QStringList wanted;
        for (const char *provider : {"CUDA", "MIGraphX", "ROCm", "OpenVINO"}) {
            if (found.contains(QLatin1String(provider))) {
                wanted.append(QLatin1String(provider));
            }
        }
        wanted.append(QString()); // the CPU, last
        const std::string path = modelPath.toStdString();
        for (const QString &provider : wanted) {
            OrtSessionOptions *options = nullptr;
            if (!ok(m_api->CreateSessionOptions(&options), error, "its options")) {
                return false;
            }
            drop(m_api->SetSessionGraphOptimizationLevel(options, ORT_ENABLE_ALL));
            QString why;
            bool added = provider.isEmpty();
            if (provider.isEmpty()) {
                // On the CPU: half its cores, the rest left to Rift Home and the apps.
                drop(m_api->SetIntraOpNumThreads(options, std::max(1, QThread::idealThreadCount() / 2)));
            } else {
                added = appendProvider(options, provider, &why);
            }
            if (added) {
                OrtStatus *status = m_api->CreateSession(m_env, path.c_str(), options, &m_session);
                if (status) {
                    why = QString::fromUtf8(m_api->GetErrorMessage(status));
                    m_api->ReleaseStatus(status);
                    m_session = nullptr;
                }
            }
            m_api->ReleaseSessionOptions(options);
            if (m_session) {
                m_provider = provider;
                break;
            }
            if (provider.isEmpty()) {
                *error = QStringLiteral("ONNX Runtime could not load the model: %1").arg(why);
                return false;
            }
            qCWarning(lcVideo3d).noquote() << "3D video: ONNX Runtime's" << provider << "provider not used:" << why;
        }
        return inspect(error);
    }

    bool run(const std::vector<float> &planes, QSize size, std::vector<float> &depth, QString *error) override
    {
        // 1 x 3 x h x w; a model for several views at once (Depth Anything 3): 1 x 1 x 3 x h x w, one view.
        const int64_t four[4] = {1, 3, size.height(), size.width()};
        const int64_t five[5] = {1, 1, 3, size.height(), size.width()};
        const int64_t *shape = m_inputRank == 5 ? five : four;
        const size_t count = size_t(3) * size.width() * size.height();
        if (planes.size() != count) {
            *error = QStringLiteral("The picture is not the size given.");
            return false;
        }
        void *data = const_cast<float *>(planes.data());
        size_t bytes = count * sizeof(float);
        if (m_inputType == ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT16) {
            m_half.resize(count);
            qFloatToFloat16(m_half.data(), planes.data(), qsizetype(count));
            data = m_half.data();
            bytes = count * sizeof(qfloat16);
        }
        OrtValue *input = nullptr;
        if (!ok(m_api->CreateTensorWithDataAsOrtValue(m_memory, data, bytes, shape, size_t(m_inputRank), m_inputType, &input), error, "the picture")) {
            return false;
        }
        const char *inputName = m_inputName.c_str();
        const char *outputName = m_outputName.c_str();
        OrtValue *output = nullptr;
        const bool ran = ok(m_api->Run(m_session, nullptr, &inputName, &input, 1, &outputName, 1, &output), error, "the model");
        m_api->ReleaseValue(input);
        if (!ran) {
            return false;
        }
        const bool read = readDepth(output, size, depth, error);
        m_api->ReleaseValue(output);
        return read;
    }

    QString name() const override
    {
        return QStringLiteral("ONNX Runtime %1 (%2)").arg(m_version, m_provider.isEmpty() ? QStringLiteral("CPU") : m_provider);
    }

    bool onCpu() const override
    {
        return m_provider.isEmpty();
    }

private:
    //! A call whose failure changes nothing here (its status freed).
    void drop(OrtStatus *status) const
    {
        if (status) {
            m_api->ReleaseStatus(status);
        }
    }

    bool ok(OrtStatus *status, QString *error, const char *what) const
    {
        if (!status) {
            return true;
        }
        *error = QStringLiteral("ONNX Runtime, %1: %2").arg(QLatin1String(what), QString::fromUtf8(m_api->GetErrorMessage(status)));
        m_api->ReleaseStatus(status);
        return false;
    }

    bool appendProvider(OrtSessionOptions *options, const QString &provider, QString *why)
    {
        OrtStatus *status = nullptr;
        if (provider == QLatin1String("CUDA")) {
            // cuDNN's libraries first, their functions for all to use: some distributions' ONNX Runtime calls cuDNN
            // without naming it as a library it needs (CachyOS's: "undefined symbol: cudnnGet..._v7").
            for (const char *cudnn : {"libcudnn.so.9", "libcudnn_graph.so.9", "libcudnn_ops.so.9", "libcudnn_cnn.so.9", "libcudnn_adv.so.9"}) {
                dlopen(cudnn, RTLD_NOW | RTLD_GLOBAL);
            }
            OrtCUDAProviderOptionsV2 *cuda = nullptr;
            status = m_api->CreateCUDAProviderOptions(&cuda);
            if (!status) {
                // The convolution algorithms found quickly, not by trying them all (seconds at the first frame).
                // The card at its PCI address, CUDA's number for it (CUDA's own order), waiting asleep.
                const int ordinal = std::max(cudaOrdinal(m_cardPci), 0);
                cudaBlockingSync(ordinal);
                const QByteArray device = QByteArray::number(ordinal);
                const char *keys[] = {"device_id", "cudnn_conv_algo_search"};
                const char *values[] = {device.constData(), "HEURISTIC"};
                status = m_api->UpdateCUDAProviderOptions(cuda, keys, values, 2);
                if (!status) {
                    status = m_api->SessionOptionsAppendExecutionProvider_CUDA_V2(options, cuda);
                }
                m_api->ReleaseCUDAProviderOptions(cuda);
            }
        } else if (provider == QLatin1String("MIGraphX")) {
            OrtMIGraphXProviderOptions migraphx{}; // all off (older ONNX Runtimes read fewer fields, all zero)
            migraphx.device_id = std::max(hipOrdinal(m_cardPci), 0); // the card at its PCI address, HIP's number for it
            migraphx.migraphx_mem_limit = SIZE_MAX;
            status = m_api->SessionOptionsAppendExecutionProvider_MIGraphX(options, &migraphx);
        } else if (provider == QLatin1String("ROCm")) {
            OrtROCMProviderOptions rocm; // its defaults, on the card at its PCI address (HIP's number for it)
            rocm.device_id = std::max(hipOrdinal(m_cardPci), 0);
            status = m_api->SessionOptionsAppendExecutionProvider_ROCM(options, &rocm);
        } else if (provider == QLatin1String("OpenVINO")) {
            const char *keys[] = {"device_type"};
            const char *values[] = {"GPU"};
            status = m_api->SessionOptionsAppendExecutionProvider_OpenVINO_V2(options, keys, values, 1);
        }
        if (status) {
            *why = QString::fromUtf8(m_api->GetErrorMessage(status));
            m_api->ReleaseStatus(status);
            return false;
        }
        return true;
    }

    //! The model's one input (a picture: 1 x 3 x height x width) and its first output (its depth).
    bool inspect(QString *error)
    {
        size_t inputs = 0;
        size_t outputs = 0;
        if (!ok(m_api->SessionGetInputCount(m_session, &inputs), error, "its inputs") || !ok(m_api->SessionGetOutputCount(m_session, &outputs), error, "its outputs")) {
            return false;
        }
        if (inputs != 1 || outputs < 1) {
            *error = QStringLiteral("The model is not a depth model this can use (%1 inputs, %2 outputs).").arg(inputs).arg(outputs);
            return false;
        }
        OrtAllocator *allocator = nullptr;
        if (!ok(m_api->GetAllocatorWithDefaultOptions(&allocator), error, "its allocator")) {
            return false;
        }
        char *text = nullptr;
        if (!ok(m_api->SessionGetInputName(m_session, 0, allocator, &text), error, "its input")) {
            return false;
        }
        m_inputName = text;
        drop(m_api->AllocatorFree(allocator, text));
        // Its depth: the output named so (Depth Anything 3 gives more), else its first.
        size_t depthOutput = 0;
        for (size_t i = 0; i < outputs; ++i) {
            if (!ok(m_api->SessionGetOutputName(m_session, i, allocator, &text), error, "its output")) {
                return false;
            }
            if (std::string(text) == "predicted_depth" || i == 0) {
                m_outputName = text;
                depthOutput = i;
            }
            drop(m_api->AllocatorFree(allocator, text));
        }
        const auto describe = [this, error](OrtTypeInfo *info, ONNXTensorElementDataType *type, std::vector<int64_t> *dims) {
            const OrtTensorTypeAndShapeInfo *tensor = nullptr;
            size_t count = 0;
            const bool read = ok(m_api->CastTypeInfoToTensorInfo(info, &tensor), error, "a tensor") && tensor
                && ok(m_api->GetTensorElementType(tensor, type), error, "a tensor's type") && ok(m_api->GetDimensionsCount(tensor, &count), error, "a tensor's shape");
            if (read) {
                dims->resize(count);
                drop(m_api->GetDimensions(tensor, dims->data(), count));
            }
            m_api->ReleaseTypeInfo(info);
            return read;
        };
        OrtTypeInfo *info = nullptr;
        std::vector<int64_t> inputDims;
        std::vector<int64_t> outputDims;
        if (!ok(m_api->SessionGetInputTypeInfo(m_session, 0, &info), error, "its input") || !describe(info, &m_inputType, &inputDims)) {
            return false;
        }
        if (!ok(m_api->SessionGetOutputTypeInfo(m_session, depthOutput, &info), error, "its output") || !describe(info, &m_outputType, &outputDims)) {
            return false;
        }
        const auto typeOk = [](ONNXTensorElementDataType type) {
            return type == ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT || type == ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT16;
        };
        const auto dimsText = [](const std::vector<int64_t> &dims) {
            QStringList parts;
            for (const int64_t d : dims) {
                parts.append(d < 0 ? QStringLiteral("?") : QString::number(d));
            }
            return parts.join(QLatin1Char('x'));
        };
        const bool picture = (inputDims.size() == 4 && (inputDims[1] == 3 || inputDims[1] < 0))
            || (inputDims.size() == 5 && (inputDims[2] == 3 || inputDims[2] < 0)); // (views x) channels x h x w
        if (!picture || !typeOk(m_inputType) || !typeOk(m_outputType)) {
            *error = QStringLiteral("The model is not a depth model this can use (its input %1 %2, output %3 %4: not a picture in, its depth out).")
                         .arg(QString::fromStdString(m_inputName), dimsText(inputDims), QString::fromStdString(m_outputName), dimsText(outputDims));
            return false;
        }
        m_inputRank = int(inputDims.size());
        qCInfo(lcVideo3d).noquote() << "3D video:" << name() << "input" << QString::fromStdString(m_inputName) << dimsText(inputDims)
                                    << (m_inputType == ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT16 ? "fp16" : "fp32") << "output"
                                    << QString::fromStdString(m_outputName) << dimsText(outputDims)
                                    << (m_outputType == ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT16 ? "fp16" : "fp32");
        return true;
    }

    bool readDepth(OrtValue *output, QSize size, std::vector<float> &depth, QString *error)
    {
        OrtTensorTypeAndShapeInfo *info = nullptr;
        if (!ok(m_api->GetTensorTypeAndShape(output, &info), error, "its depth")) {
            return false;
        }
        size_t count = 0;
        drop(m_api->GetDimensionsCount(info, &count));
        std::vector<int64_t> dims(count);
        drop(m_api->GetDimensions(info, dims.data(), count));
        m_api->ReleaseTensorTypeAndShapeInfo(info);
        // 1 x height x width (or 1 x 1 x height x width): the picture's size.
        if (dims.size() < 2 || dims[dims.size() - 1] != size.width() || dims[dims.size() - 2] != size.height()) {
            *error = QStringLiteral("The model's depth is not the picture's size.");
            return false;
        }
        void *data = nullptr;
        if (!ok(m_api->GetTensorMutableData(output, &data), error, "its depth")) {
            return false;
        }
        const size_t pixels = size_t(size.width()) * size.height();
        depth.resize(pixels);
        if (m_outputType == ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT16) {
            qFloatFromFloat16(depth.data(), static_cast<const qfloat16 *>(data), qsizetype(pixels));
        } else {
            std::copy_n(static_cast<const float *>(data), pixels, depth.begin());
        }
        return true;
    }

    const OrtApi *m_api = nullptr;
    OrtEnv *m_env = nullptr;
    OrtMemoryInfo *m_memory = nullptr;
    OrtSession *m_session = nullptr;
    std::string m_inputName;
    std::string m_outputName;
    ONNXTensorElementDataType m_inputType = ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT;
    int m_inputRank = 4; //!< 5: views x channels x h x w
    ONNXTensorElementDataType m_outputType = ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT;
    QString m_version;
    QString m_provider; //!< the graphics card's provider used; empty: the CPU
    QString m_cardPci; //!< the card's PCI address (empty: the provider's first)
    std::vector<qfloat16> m_half;
};

} // namespace

std::unique_ptr<DepthRunner> createOnnxRuntimeRunner(const QString &modelPath, const QString &cardPci, QString *error)
{
    auto runner = std::make_unique<OnnxRuntimeRunner>();
    if (!runner->init(modelPath, cardPci, error)) {
        return nullptr;
    }
    return runner;
}

} // namespace RiftHome::Video3d
