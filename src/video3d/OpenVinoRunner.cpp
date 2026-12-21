// SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
// SPDX-License-Identifier: Apache-2.0
#include "video3d/DepthRunner.hpp"

#include <QDir>
#include <QFloat16>
#include <QLoggingCategory>
#include <QRegularExpression>

#include <dlfcn.h>

#include <cstdint>
#include <cstring>

Q_DECLARE_LOGGING_CATEGORY(lcVideo3d)

/*!
 * The depth model on OpenVINO (Intel's runtime: its Arc and other graphics cards), through its C library loaded when
 * used (dlopen): an Intel card that is not the headset's (DepthCard) runs the model, the headset's card left to the
 * frames. The ONNX model read as it is; its input set to the picture's size; half precision on the card.
 */
namespace RiftHome::Video3d
{
namespace
{

// OpenVINO's C API (openvino/c/*.h, 2023.1 on), only what is used: its handles opaque, its structures as declared there.
struct ov_core_t;
struct ov_model_t;
struct ov_compiled_model_t;
struct ov_infer_request_t;
struct ov_tensor_t;
struct ov_output_const_port_t;
struct ov_shape_t {
    int64_t rank;
    int64_t *dims;
};
struct ov_dimension_t {
    int64_t min;
    int64_t max;
};
struct ov_partial_shape_t {
    ov_dimension_t rank;
    ov_dimension_t *dims;
};
struct ov_available_devices_t {
    char **devices;
    size_t size;
};
struct ov_version_t {
    const char *buildNumber;
    const char *description;
};
using ov_status_e = int; // 0: OK
constexpr int kF16 = 3; // ov_element_type_e
constexpr int kF32 = 4;

struct OpenVino {
    ov_status_e (*getVersion)(ov_version_t *) = nullptr;
    void (*versionFree)(ov_version_t *) = nullptr;
    ov_status_e (*coreCreate)(ov_core_t **) = nullptr;
    void (*coreFree)(ov_core_t *) = nullptr;
    ov_status_e (*availableDevices)(const ov_core_t *, ov_available_devices_t *) = nullptr;
    void (*availableDevicesFree)(ov_available_devices_t *) = nullptr;
    ov_status_e (*getProperty)(const ov_core_t *, const char *, const char *, char **) = nullptr;
    void (*free)(const char *) = nullptr;
    ov_status_e (*readModel)(const ov_core_t *, const char *, const char *, ov_model_t **) = nullptr;
    void (*modelFree)(ov_model_t *) = nullptr;
    ov_status_e (*reshape)(const ov_model_t *, const ov_partial_shape_t) = nullptr;
    ov_status_e (*partialShapeStatic)(int64_t, const int64_t *, ov_partial_shape_t *) = nullptr;
    void (*partialShapeFree)(ov_partial_shape_t *) = nullptr;
    ov_status_e (*modelInput)(const ov_model_t *, ov_output_const_port_t **) = nullptr;
    ov_status_e (*portType)(const ov_output_const_port_t *, int *) = nullptr;
    void (*portFree)(ov_output_const_port_t *) = nullptr;
    ov_status_e (*compile)(const ov_core_t *, const ov_model_t *, const char *, size_t, ov_compiled_model_t **, ...) = nullptr;
    void (*compiledFree)(ov_compiled_model_t *) = nullptr;
    ov_status_e (*createRequest)(const ov_compiled_model_t *, ov_infer_request_t **) = nullptr;
    void (*requestFree)(ov_infer_request_t *) = nullptr;
    ov_status_e (*shapeCreate)(int64_t, const int64_t *, ov_shape_t *) = nullptr;
    ov_status_e (*shapeFree)(ov_shape_t *) = nullptr;
    ov_status_e (*tensorFromHost)(int, const ov_shape_t, void *, ov_tensor_t **) = nullptr;
    void (*tensorFree)(ov_tensor_t *) = nullptr;
    ov_status_e (*tensorShape)(const ov_tensor_t *, ov_shape_t *) = nullptr;
    ov_status_e (*tensorType)(const ov_tensor_t *, int *) = nullptr;
    ov_status_e (*tensorData)(const ov_tensor_t *, void **) = nullptr;
    ov_status_e (*setInput)(ov_infer_request_t *, const ov_tensor_t *) = nullptr;
    ov_status_e (*infer)(ov_infer_request_t *) = nullptr;
    ov_status_e (*getOutput)(const ov_infer_request_t *, ov_tensor_t **) = nullptr;
    const char *(*lastError)() = nullptr;

    bool load(QString *error)
    {
        void *library = nullptr;
        // The unversioned name (a development link), else the library's own versioned name in the usual places.
        QStringList names{QStringLiteral("libopenvino_c.so")};
        for (const char *dir : {"/usr/lib", "/usr/lib64", "/usr/lib/x86_64-linux-gnu", "/usr/local/lib", "/opt/intel/openvino/runtime/lib/intel64"}) {
            for (const QString &file : QDir(QString::fromLatin1(dir)).entryList({QStringLiteral("libopenvino_c.so.*")}, QDir::Files, QDir::Name | QDir::Reversed)) {
                names << QString::fromLatin1(dir) + QLatin1Char('/') + file;
            }
        }
        for (const QString &name : names) {
            if ((library = dlopen(name.toLocal8Bit().constData(), RTLD_NOW | RTLD_LOCAL))) {
                break;
            }
        }
        if (!library) {
            *error = QStringLiteral("OpenVINO is not installed (its libopenvino_c).");
            return false;
        }
        bool all = true;
        const auto get = [&](auto &function, const char *name) {
            function = reinterpret_cast<std::remove_reference_t<decltype(function)>>(dlsym(library, name));
            all = all && function;
        };
        get(getVersion, "ov_get_openvino_version");
        get(versionFree, "ov_version_free");
        get(coreCreate, "ov_core_create");
        get(coreFree, "ov_core_free");
        get(availableDevices, "ov_core_get_available_devices");
        get(availableDevicesFree, "ov_available_devices_free");
        get(getProperty, "ov_core_get_property");
        get(free, "ov_free");
        get(readModel, "ov_core_read_model");
        get(modelFree, "ov_model_free");
        get(reshape, "ov_model_reshape_single_input");
        get(partialShapeStatic, "ov_partial_shape_create_static");
        get(partialShapeFree, "ov_partial_shape_free");
        get(modelInput, "ov_model_const_input");
        get(portType, "ov_port_get_element_type");
        get(portFree, "ov_output_const_port_free");
        get(compile, "ov_core_compile_model");
        get(compiledFree, "ov_compiled_model_free");
        get(createRequest, "ov_compiled_model_create_infer_request");
        get(requestFree, "ov_infer_request_free");
        get(shapeCreate, "ov_shape_create");
        get(shapeFree, "ov_shape_free");
        get(tensorFromHost, "ov_tensor_create_from_host_ptr");
        get(tensorFree, "ov_tensor_free");
        get(tensorShape, "ov_tensor_get_shape");
        get(tensorType, "ov_tensor_get_element_type");
        get(tensorData, "ov_tensor_data");
        get(setInput, "ov_infer_request_set_input_tensor");
        get(infer, "ov_infer_request_infer");
        get(getOutput, "ov_infer_request_get_output_tensor");
        get(lastError, "ov_get_last_err_msg");
        if (!all) {
            *error = QStringLiteral("This OpenVINO is too old: 3D video needs 2023.1 or newer.");
        }
        return all;
    }

    bool ok(ov_status_e status, QString *error, const char *what) const
    {
        if (status == 0) {
            return true;
        }
        const char *message = lastError ? lastError() : nullptr;
        *error = QStringLiteral("OpenVINO, %1: %2").arg(QLatin1String(what), message && *message ? QString::fromUtf8(message) : QString::number(status));
        return false;
    }

    QString property(ov_core_t *core, const QByteArray &device, const char *key) const
    {
        char *value = nullptr;
        if (getProperty(core, device.constData(), key, &value) != 0 || !value) {
            return {};
        }
        const QString text = QString::fromUtf8(value);
        free(value);
        return text;
    }
};

//! "0000:05:00.0" (domain:bus:device.function, hexadecimal) and OpenVINO's "{domain: 0 bus: 5 device: 0x0 function: 0}".
bool samePci(const QString &address, const QString &openVino)
{
    static const QRegularExpression ours(QStringLiteral("^([0-9a-fA-F]+):([0-9a-fA-F]+):([0-9a-fA-F]+)\\.([0-9a-fA-F]+)$"));
    static const QRegularExpression theirs(QStringLiteral("domain:\\s*(\\w+)\\s+bus:\\s*(\\w+)\\s+device:\\s*(\\w+)\\s+function:\\s*(\\w+)"));
    const QRegularExpressionMatch a = ours.match(address);
    const QRegularExpressionMatch b = theirs.match(openVino);
    if (!a.hasMatch() || !b.hasMatch()) {
        return false;
    }
    for (int i = 1; i <= 4; ++i) {
        bool okA = false, okB = false;
        const qulonglong x = a.captured(i).toULongLong(&okA, 16);
        const qulonglong y = b.captured(i).toULongLong(&okB, 0); // decimal, or 0x hexadecimal
        if (!okA || !okB || x != y) {
            return false;
        }
    }
    return true;
}

class OpenVinoRunner : public DepthRunner
{
public:
    ~OpenVinoRunner() override
    {
        release();
        if (m_model) {
            m_ov.modelFree(m_model);
        }
        if (m_core) {
            m_ov.coreFree(m_core);
        }
    }

    bool init(const QString &modelPath, const QString &cacheDir, const QString &pci, QString *error)
    {
        if (!m_ov.load(error)) {
            return false;
        }
        ov_version_t version{};
        if (m_ov.getVersion(&version) == 0) {
            m_version = QString::fromUtf8(version.buildNumber).section(QLatin1Char('-'), 0, 0);
            m_ov.versionFree(&version);
        }
        if (!m_ov.ok(m_ov.coreCreate(&m_core), error, "its core")) {
            return false;
        }
        // The card: the graphics device at that PCI address (Vulkan's, DepthCard), else the first discrete one of
        // Intel's (OpenVINO's graphics devices are Intel's, and others' through OpenCL: not for this).
        ov_available_devices_t devices{};
        if (!m_ov.ok(m_ov.availableDevices(m_core, &devices), error, "its devices")) {
            return false;
        }
        for (size_t i = 0; i < devices.size && m_device.isEmpty(); ++i) {
            const QByteArray device(devices.devices[i]);
            if (!device.startsWith("GPU")) {
                continue;
            }
            const QString name = m_ov.property(m_core, device, "FULL_DEVICE_NAME");
            const bool chosen = pci.isEmpty() ? name.contains(QLatin1String("Intel")) && name.contains(QLatin1String("dGPU"))
                                              : samePci(pci, m_ov.property(m_core, device, "DEVICE_PCI_INFO"));
            if (chosen) {
                m_device = device;
                m_cardName = name.section(QLatin1String(" ("), 0, 0).remove(QStringLiteral("(R)")).remove(QStringLiteral("(TM)")).simplified();
            }
        }
        m_ov.availableDevicesFree(&devices);
        if (m_device.isEmpty()) {
            *error = pci.isEmpty() ? QStringLiteral("OpenVINO finds no Intel graphics card of its own.")
                                   : QStringLiteral("OpenVINO does not run on the card at %1.").arg(pci);
            return false;
        }
        if (!m_ov.ok(m_ov.readModel(m_core, modelPath.toLocal8Bit().constData(), nullptr, &m_model), error, "the model")) {
            return false;
        }
        ov_output_const_port_t *input = nullptr;
        if (m_ov.modelInput(m_model, &input) == 0 && input) {
            m_ov.portType(input, &m_inputType);
            m_ov.portFree(input);
        }
        m_cacheDir = cacheDir.toLocal8Bit();
        if (!m_cacheDir.isEmpty()) {
            QDir().mkpath(cacheDir);
        }
        return true;
    }

    bool run(const std::vector<float> &planes, QSize size, std::vector<float> &depth, QString *error) override
    {
        const size_t count = size_t(3) * size.width() * size.height();
        if (planes.size() != count) {
            *error = QStringLiteral("The picture is not the size given.");
            return false;
        }
        if (size != m_size && !compileFor(size, error)) {
            return false;
        }
        const int64_t dims[4] = {1, 3, size.height(), size.width()};
        ov_shape_t shape{};
        if (!m_ov.ok(m_ov.shapeCreate(4, dims, &shape), error, "the picture's shape")) {
            return false;
        }
        void *data = const_cast<float *>(planes.data());
        int type = kF32;
        if (m_inputType == kF16) {
            m_half.resize(count);
            qFloatToFloat16(m_half.data(), planes.data(), qsizetype(count));
            data = m_half.data();
            type = kF16;
        }
        ov_tensor_t *tensor = nullptr;
        const bool made = m_ov.ok(m_ov.tensorFromHost(type, shape, data, &tensor), error, "the picture");
        m_ov.shapeFree(&shape);
        if (!made) {
            return false;
        }
        const bool ran = m_ov.ok(m_ov.setInput(m_request, tensor), error, "the picture") && m_ov.ok(m_ov.infer(m_request), error, "the model");
        m_ov.tensorFree(tensor);
        if (!ran) {
            return false;
        }
        ov_tensor_t *output = nullptr;
        if (!m_ov.ok(m_ov.getOutput(m_request, &output), error, "its depth")) {
            return false;
        }
        const bool read = readDepth(output, size, depth, error);
        m_ov.tensorFree(output);
        return read;
    }

    QString name() const override
    {
        return QStringLiteral("OpenVINO %1 on %2").arg(m_version, m_cardName);
    }

private:
    void release()
    {
        if (m_request) {
            m_ov.requestFree(m_request);
            m_request = nullptr;
        }
        if (m_compiled) {
            m_ov.compiledFree(m_compiled);
            m_compiled = nullptr;
        }
    }

    //! The model at the picture's size, compiled for the card (half precision, the shortest time a picture; kept in the
    //! cache, so the next start compiles in a moment).
    bool compileFor(QSize size, QString *error)
    {
        release();
        m_size = QSize();
        const int64_t dims[4] = {1, 3, size.height(), size.width()};
        ov_partial_shape_t shape{};
        if (!m_ov.ok(m_ov.partialShapeStatic(4, dims, &shape), error, "the picture's shape")) {
            return false;
        }
        const bool reshaped = m_ov.ok(m_ov.reshape(m_model, shape), error, "the model at the picture's size");
        m_ov.partialShapeFree(&shape);
        if (!reshaped) {
            return false;
        }
        // (GPU_QUEUE_THROTTLE LOW: waiting for the card, the thread sleeps instead of polling a CPU core at full speed.)
        const ov_status_e status = m_cacheDir.isEmpty()
            ? m_ov.compile(m_core, m_model, m_device.constData(), 6, &m_compiled, "INFERENCE_PRECISION_HINT", "f16", "PERFORMANCE_HINT", "LATENCY",
                           "GPU_QUEUE_THROTTLE", "LOW")
            : m_ov.compile(m_core, m_model, m_device.constData(), 8, &m_compiled, "INFERENCE_PRECISION_HINT", "f16", "PERFORMANCE_HINT", "LATENCY",
                           "GPU_QUEUE_THROTTLE", "LOW", "CACHE_DIR", m_cacheDir.constData());
        if (!m_ov.ok(status, error, "the model for the card") || !m_ov.ok(m_ov.createRequest(m_compiled, &m_request), error, "its request")) {
            release();
            return false;
        }
        m_size = size;
        return true;
    }

    bool readDepth(ov_tensor_t *output, QSize size, std::vector<float> &depth, QString *error)
    {
        ov_shape_t shape{};
        if (!m_ov.ok(m_ov.tensorShape(output, &shape), error, "its depth")) {
            return false;
        }
        // 1 x height x width (or 1 x 1 x height x width): the picture's size.
        const bool fits = shape.rank >= 2 && shape.dims[shape.rank - 1] == size.width() && shape.dims[shape.rank - 2] == size.height();
        m_ov.shapeFree(&shape);
        if (!fits) {
            *error = QStringLiteral("The model's depth is not the picture's size.");
            return false;
        }
        int type = kF32;
        void *data = nullptr;
        if (!m_ov.ok(m_ov.tensorType(output, &type), error, "its depth") || !m_ov.ok(m_ov.tensorData(output, &data), error, "its depth")) {
            return false;
        }
        const size_t pixels = size_t(size.width()) * size.height();
        depth.resize(pixels);
        if (type == kF16) {
            qFloatFromFloat16(depth.data(), static_cast<const qfloat16 *>(data), qsizetype(pixels));
        } else if (type == kF32) {
            std::memcpy(depth.data(), data, pixels * sizeof(float));
        } else {
            *error = QStringLiteral("The model's depth is not in floating point.");
            return false;
        }
        return true;
    }

    OpenVino m_ov;
    ov_core_t *m_core = nullptr;
    ov_model_t *m_model = nullptr;
    ov_compiled_model_t *m_compiled = nullptr;
    ov_infer_request_t *m_request = nullptr;
    QByteArray m_device; //!< "GPU.0"
    QByteArray m_cacheDir;
    QString m_cardName;
    QString m_version;
    QSize m_size; //!< the size compiled for
    int m_inputType = kF32;
    std::vector<qfloat16> m_half;
};

} // namespace

std::unique_ptr<DepthRunner> createOpenVinoRunner(const QString &modelPath, const QString &cacheDir, const QString &pci, QString *error)
{
    auto runner = std::make_unique<OpenVinoRunner>();
    if (!runner->init(modelPath, cacheDir, pci, error)) {
        return nullptr;
    }
    return runner;
}

} // namespace RiftHome::Video3d
