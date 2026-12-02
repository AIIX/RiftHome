// SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
// SPDX-License-Identifier: Apache-2.0
#include "settings/Video3dSetup.hpp"

#include "settings/Backends.hpp"

#include <QDir>
#include <QNetworkReply>
#include <QNetworkRequest>

namespace RiftHome::Settings
{

using namespace RiftHome::Video3d;

Video3dSetup::Video3dSetup(RiftSettings *settings, QObject *parent)
    : QObject(parent)
    , m_settings(settings)
{
    m_network.setRedirectPolicy(QNetworkRequest::NoLessSafeRedirectPolicy); // the release's own host, then its file store
    connect(m_settings, &RiftSettings::changed, this, &Video3dSetup::changed);
    refresh();
}

Video3dSetup::~Video3dSetup()
{
    for (auto &[id, d] : m_downloads) {
        if (d->reply) {
            d->reply->abort();
        }
    }
}

void Video3dSetup::refresh()
{
    m_tensorRt = tensorRtStatus();
    m_onnxRuntime = onnxRuntimeStatus();
    Q_EMIT changed();
}

QString Video3dSetup::chosenRuntime() const
{
    return m_settings->video3d().value(QStringLiteral("runtime")).toString();
}

QString Video3dSetup::chosenModel() const
{
    return m_settings->video3d().value(QStringLiteral("model")).toString();
}

QVariantList Video3dSetup::runtimes() const
{
    const auto row = [](const QString &id, const QString &name, const RuntimeStatus &s, const QString &detail, bool caution) {
        return QVariantMap{{QStringLiteral("id"), id},
                           {QStringLiteral("name"), name},
                           {QStringLiteral("available"), s.available},
                           {QStringLiteral("detail"), s.available ? detail : s.reason},
                           {QStringLiteral("caution"), caution}};
    };
    const bool cpuOnly = m_onnxRuntime.available && m_onnxRuntime.gpuProviders.isEmpty();
    const QString onnxDetail = cpuOnly
        ? QStringLiteral("No graphics card support in this build: on the CPU, far too slow for video. Install a build for your card: CUDA or "
                         "TensorRT for NVIDIA, MIGraphX or ROCm for AMD, OpenVINO for Intel.")
        : QStringLiteral("On the graphics card through %1.").arg(m_onnxRuntime.gpuProviders.join(QStringLiteral(", ")));
    return {row(runtimeId(Runtime::TensorRt), QStringLiteral("TensorRT"), m_tensorRt,
                QStringLiteral("NVIDIA's own, the fastest on an NVIDIA card. A model's first use prepares it for your card: about a minute, once."),
                false),
            row(runtimeId(Runtime::OnnxRuntime), QStringLiteral("ONNX Runtime"), m_onnxRuntime, onnxDetail, cpuOnly)};
}

QVariantList Video3dSetup::models() const
{
    QVariantList list;
    for (const DepthModel &model : depthModels()) {
        const auto d = m_downloads.find(model.id);
        const auto error = m_errors.find(model.id);
        list.append(QVariantMap{{QStringLiteral("id"), model.id},
                                {QStringLiteral("name"), model.name},
                                {QStringLiteral("bytes"), model.bytes()},
                                {QStringLiteral("license"), model.license},
                                {QStringLiteral("source"), model.source},
                                {QStringLiteral("note"), model.note},
                                {QStringLiteral("downloaded"), modelDownloaded(model)},
                                {QStringLiteral("downloading"), d != m_downloads.end()},
                                {QStringLiteral("progress"), d != m_downloads.end() ? double(d->second->done + d->second->received) / double(model.bytes()) : 0.0},
                                {QStringLiteral("error"), error != m_errors.end() ? error->second : QString()}});
    }
    return list;
}

QVariantList Video3dSetup::notices() const
{
    QVariantList list;
    const auto add = [&list](const char *level, const QString &text) {
        list.append(QVariantMap{{QStringLiteral("level"), QLatin1String(level)}, {QStringLiteral("text"), text}});
    };
    add("warning", QStringLiteral("Experimental. The depth is a model's estimate from a flat picture: things can look like flat cut-outs, edges can show "
                                  "halos, and it is not a real 3D film. It needs a capable graphics card; on a slower one the 3D shows late or "
                                  "not at all."));
    if (!m_tensorRt.available && !m_onnxRuntime.available) {
        add("warning", QStringLiteral("Neither runtime is installed: install ONNX Runtime (any graphics card) or, on an NVIDIA card, TensorRT, then "
                                      "open this again."));
    }
    return list;
}

bool Video3dSetup::ready() const
{
    return Video3d::ready(QJsonObject::fromVariantMap(m_settings->video3d()));
}

QString Video3dSetup::summary() const
{
    const DepthModel *model = depthModel(chosenModel());
    const std::optional<Runtime> runtime = runtimeFromId(chosenRuntime());
    if (ready() && model && runtime) {
        return QStringLiteral("Ready: %1 with %2. Turn it on in a window's menu (3D).")
            .arg(model->name, *runtime == Runtime::TensorRt ? QStringLiteral("TensorRT") : QStringLiteral("ONNX Runtime"));
    }
    return QStringLiteral("Not set up: a window's 2D video in 3D, from a depth model you download (experimental).");
}

void Video3dSetup::setRuntime(const QString &id)
{
    if (runtimeFromId(id)) {
        m_settings->setVideo3dOption(QStringLiteral("runtime"), id);
    }
}

void Video3dSetup::useModel(const QString &id)
{
    if (const DepthModel *model = depthModel(id); model && modelDownloaded(*model)) {
        m_settings->setVideo3dOption(QStringLiteral("model"), id);
    }
}

void Video3dSetup::download(const QString &id)
{
    const DepthModel *model = depthModel(id);
    if (!model || model->files.empty() || m_downloads.contains(id) || modelDownloaded(*model)) {
        return;
    }
    m_errors.erase(id);
    if (!QDir().mkpath(modelDir(*model))) {
        m_errors[id] = QStringLiteral("Could not make %1.").arg(modelDir(*model));
        Q_EMIT changed();
        return;
    }
    auto d = std::make_unique<Download>();
    Download *raw = d.get();
    m_downloads[id] = std::move(d);
    if (!start(id, raw)) {
        m_downloads.erase(id);
    }
    Q_EMIT changed();
}

bool Video3dSetup::start(const QString &id, Download *d)
{
    const DepthModel *model = depthModel(id);
    const ModelFile &file = model->files[d->index];
    d->file = std::make_unique<QFile>(modelDir(*model) + QLatin1Char('/') + file.name + QStringLiteral(".part"));
    d->hash.reset();
    d->received = 0;
    if (!d->file->open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        m_errors[id] = QStringLiteral("Could not write %1.").arg(d->file->fileName());
        return false;
    }
    QNetworkRequest request{QUrl(file.url)};
    request.setHeader(QNetworkRequest::UserAgentHeader, QStringLiteral("Rift Home"));
    d->reply = m_network.get(request);
    connect(d->reply, &QNetworkReply::readyRead, this, [this, d] {
        const QByteArray chunk = d->reply->readAll();
        d->file->write(chunk);
        d->hash.addData(chunk);
        d->received += chunk.size();
        Q_EMIT changed();
    });
    connect(d->reply, &QNetworkReply::finished, this, [this, id] {
        finish(id);
    });
    return true;
}

void Video3dSetup::finish(const QString &id)
{
    const auto it = m_downloads.find(id);
    if (it == m_downloads.end()) {
        return;
    }
    Download *d = it->second.get();
    const DepthModel *model = depthModel(id);
    const ModelFile &file = model->files[d->index];
    if (d->reply) {
        const QByteArray rest = d->reply->readAll();
        d->file->write(rest);
        d->hash.addData(rest);
        d->received += rest.size();
    }
    d->file->close();
    const bool cancelled = d->reply && d->reply->error() == QNetworkReply::OperationCanceledError;
    QString error;
    if (d->reply && d->reply->error() != QNetworkReply::NoError && !cancelled) {
        error = QStringLiteral("Download failed: %1").arg(d->reply->errorString());
    } else if (!cancelled && (d->received != file.bytes || QString::fromLatin1(d->hash.result().toHex()) != file.sha256)) {
        error = QStringLiteral("The download did not match the release (a different file or a broken transfer): not kept. Try again.");
    }
    const QString kept = modelDir(*model) + QLatin1Char('/') + file.name;
    if (error.isEmpty() && !cancelled) {
        QFile::remove(kept);
        if (!d->file->rename(kept)) {
            error = QStringLiteral("Could not keep %1.").arg(kept);
        }
    }
    if (d->reply) {
        d->reply->deleteLater();
    }
    if (error.isEmpty() && !cancelled && d->index + 1 < model->files.size()) {
        // The next of its files.
        d->done += file.bytes;
        ++d->index;
        if (start(id, d)) {
            Q_EMIT changed();
            return;
        }
        error = m_errors[id];
    }
    if (!error.isEmpty() || cancelled) {
        d->file->remove();
        QDir(modelDir(*model)).removeRecursively(); // nothing half of it kept
    }
    if (!error.isEmpty()) {
        m_errors[id] = error;
    }
    m_downloads.erase(it);
    // The first model downloaded is the one used (until another is chosen).
    if (error.isEmpty() && !cancelled && !depthModel(chosenModel())) {
        useModel(id);
    }
    Q_EMIT changed();
}

void Video3dSetup::cancel(const QString &id)
{
    if (const auto it = m_downloads.find(id); it != m_downloads.end() && it->second->reply) {
        it->second->reply->abort(); // finished: the partial file goes
    }
}

void Video3dSetup::remove(const QString &id)
{
    const DepthModel *model = depthModel(id);
    if (!model) {
        return;
    }
    QDir(modelDir(*model)).removeRecursively();
    m_errors.erase(id);
    // The one in use gone: another downloaded one instead, else none (the settings change, so Rift Home's windows stop
    // offering 3D at once).
    if (chosenModel() == id) {
        QString next;
        for (const DepthModel &other : depthModels()) {
            if (modelDownloaded(other)) {
                next = other.id;
                break;
            }
        }
        m_settings->setVideo3dOption(QStringLiteral("model"), next);
    }
    Q_EMIT changed();
}

} // namespace RiftHome::Settings
