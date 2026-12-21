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
    m_openVino = openVinoStatus();
    // The cards as Rift Home sees them (the headset's card it kept, from its state folder: the one beside settings.json).
    const QString stateDir = qEnvironmentVariableIsSet("RIFT_HOME_STATE_DIR") ? qEnvironmentVariable("RIFT_HOME_STATE_DIR")
                                                                             : QDir::homePath() + QStringLiteral("/.local/state/rift-home");
    m_gpu = App::GpuProfile::detect(App::GpuProfile::rememberedHeadsetCard(stateDir));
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

const RuntimeStatus &Video3dSetup::status(Runtime runtime) const
{
    return runtime == Runtime::TensorRt ? m_tensorRt : runtime == Runtime::OpenVino ? m_openVino : m_onnxRuntime;
}

Runtime Video3dSetup::runtimeOn(const App::GpuDevice *card) const
{
    const Runtime chosen = runtimeFromId(chosenRuntime()).value_or(Runtime::OnnxRuntime);
    return card ? runtimeForCard(chosen, card->vendorId, m_onnxRuntime.gpuProviders, m_tensorRt.available) : chosen;
}

const App::GpuDevice *Video3dSetup::cardInUse() const
{
    const App::GpuDevice *second = m_gpu.secondCard();
    if (second && depthCardFromId(m_settings->video3d().value(QStringLiteral("device")).toString()) == DepthCard::Second
        && status(runtimeOn(second)).available) {
        return second;
    }
    return m_gpu.gpu();
}

QString Video3dSetup::runtimeInUse() const
{
    return runtimeId(runtimeOn(cardInUse()));
}

namespace
{

QString cardName(const App::GpuDevice &card)
{
    QString name = card.name;
    return name.remove(QStringLiteral("(R)")).remove(QStringLiteral("(TM)"), Qt::CaseInsensitive).simplified();
}

} // namespace

QVariantList Video3dSetup::runtimes() const
{
    // On the card the model runs on: a runtime installed but not for that card is not offered, and says why.
    const App::GpuDevice *card = cardInUse();
    const auto row = [this, card](Runtime runtime, const QString &name, const QString &detail, bool caution) {
        const RuntimeStatus &s = status(runtime);
        const bool fits = !card || runsOnCard(runtime, card->vendorId, m_onnxRuntime.gpuProviders)
            || (runtime == Runtime::OnnxRuntime && m_onnxRuntime.gpuProviders.isEmpty());
        QString why = s.reason;
        if (s.available && !fits) {
            const QString on = card->name.isEmpty() ? QStringLiteral("this card") : cardName(*card);
            why = runtime == Runtime::TensorRt ? QStringLiteral("For NVIDIA cards only: the depth model runs on the %1.").arg(on)
                : runtime == Runtime::OpenVino ? QStringLiteral("For Intel cards only: the depth model runs on the %1.").arg(on)
                                               : QStringLiteral("This build has no support for the %1 (it has %2).")
                                                     .arg(on, m_onnxRuntime.gpuProviders.join(QStringLiteral(", ")));
        }
        return QVariantMap{{QStringLiteral("id"), runtimeId(runtime)},
                           {QStringLiteral("name"), name},
                           {QStringLiteral("available"), s.available && fits},
                           {QStringLiteral("detail"), s.available && fits ? detail : why},
                           {QStringLiteral("caution"), caution}};
    };
    const bool cpuOnly = m_onnxRuntime.available && m_onnxRuntime.gpuProviders.isEmpty();
    const QString onnxDetail = cpuOnly
        ? QStringLiteral("No graphics card support in this build: on the CPU, far too slow for video. Install a build for your card: CUDA or "
                         "TensorRT for NVIDIA, MIGraphX or ROCm for AMD, OpenVINO for Intel.")
        : QStringLiteral("On the graphics card through %1.").arg(m_onnxRuntime.gpuProviders.join(QStringLiteral(", ")));
    return {row(Runtime::TensorRt, QStringLiteral("TensorRT"),
                QStringLiteral("NVIDIA's own, the fastest on an NVIDIA card. A model's first use prepares it for your card: about a minute, once."),
                false),
            row(Runtime::OnnxRuntime, QStringLiteral("ONNX Runtime"), onnxDetail, cpuOnly),
            row(Runtime::OpenVino, QStringLiteral("OpenVINO"),
                QStringLiteral("Intel's own, for Intel Arc cards. A model's first use prepares it for your card: a few seconds, once."), false)};
}

QVariantList Video3dSetup::cards() const
{
    const App::GpuDevice *headset = m_gpu.gpu();
    const App::GpuDevice *second = m_gpu.secondCard();
    const auto shownName = [](const App::GpuDevice &card) {
        return cardName(card);
    };
    QVariantList rows;
    rows << QVariantMap{{QStringLiteral("id"), depthCardId(DepthCard::Headset)},
                        {QStringLiteral("name"), QStringLiteral("The headset's card")},
                        {QStringLiteral("available"), true},
                        {QStringLiteral("detail"), headset && !headset->name.isEmpty() ? shownName(*headset) + QStringLiteral(": the depth model shares it with the picture.")
                                                                                       : QStringLiteral("The card the headset is plugged into.")},
                        {QStringLiteral("caution"), false}};
    QString detail;
    bool available = false;
    // A graphics device Vulkan has no driver for (its kernel driver is there, its Vulkan driver not installed): Vulkan,
    // which tells cards apart, does not see it. Said so, with the package that adds it (never used without it).
    const App::GpuDevice *unseen = nullptr;
    for (size_t i = 0; i < m_gpu.devices.size(); ++i) {
        if (m_gpu.devices[i].kind == App::GpuDevice::Kind::Unknown && (!m_gpu.chosen || i != *m_gpu.chosen)) {
            unseen = &m_gpu.devices[i];
        }
    }
    if (!second && unseen) {
        const App::GpuVendor vendor = App::GpuProfile::vendorOf(unseen->vendorId);
        const QString package = vendor == App::GpuVendor::Intel ? QStringLiteral("vulkan-intel (Mesa's Intel Vulkan driver)")
            : vendor == App::GpuVendor::Amd                     ? QStringLiteral("vulkan-radeon (Mesa's AMD Vulkan driver)")
            : vendor == App::GpuVendor::Nvidia                  ? QStringLiteral("NVIDIA's Vulkan driver (nvidia-utils)")
                                                                : QStringLiteral("its Vulkan driver");
        detail = QStringLiteral("Another graphics card is here (%1, %2) without a Vulkan driver, so it cannot be told apart from a processor's own "
                                "graphics. Install %3 to use it.")
                     .arg(unseen->card.section(QLatin1Char('/'), -1), unseen->kernelDriver, package);
    } else if (!second) {
        detail = QStringLiteral("None here: one dedicated graphics card. (A processor's own graphics is never used: slower than the headset's card.)");
    } else {
        const Runtime runtime = runtimeOn(second);
        const RuntimeStatus &status = this->status(runtime);
        const QString runtimeName = runtime == Runtime::TensorRt ? QStringLiteral("TensorRT") : runtime == Runtime::OpenVino ? QStringLiteral("OpenVINO")
                                                                                                                             : QStringLiteral("ONNX Runtime");
        available = status.available;
        detail = available ? QStringLiteral("%1, through %2: the headset's card is left to the picture, smoother with several windows and fast video.")
                                 .arg(shownName(*second), runtimeName)
                           : QStringLiteral("%1: needs %2. %3").arg(shownName(*second), runtimeName, status.reason);
    }
    rows << QVariantMap{{QStringLiteral("id"), depthCardId(DepthCard::Second)},
                        {QStringLiteral("name"), QStringLiteral("A second card")},
                        {QStringLiteral("available"), available},
                        {QStringLiteral("detail"), detail},
                        {QStringLiteral("caution"), (second && !available) || (!second && unseen)}};
    return rows;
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
    add("info", QStringLiteral("The depth model runs on a graphics card: a faster card gives finer depth, and a second graphics card in the "
                               "computer can run it on its own (Graphics card, below)."));
    return list; // what is still missing: needs(), at the top of the sheet
}

bool Video3dSetup::ready() const
{
    return Video3d::ready(QJsonObject::fromVariantMap(m_settings->video3d()));
}

QString Video3dSetup::summary() const
{
    const DepthModel *model = depthModel(chosenModel());
    if (ready() && model) {
        const App::GpuDevice *card = cardInUse();
        const Runtime runtime = runtimeOn(card);
        const QString runtimeName = runtime == Runtime::TensorRt ? QStringLiteral("TensorRT") : runtime == Runtime::OpenVino ? QStringLiteral("OpenVINO")
                                                                                                                             : QStringLiteral("ONNX Runtime");
        return card && !card->name.isEmpty() ? QStringLiteral("Ready: %1 with %2 on the %3. Turn it on in a window's menu (3D).").arg(model->name, runtimeName, cardName(*card))
                                             : QStringLiteral("Ready: %1 with %2. Turn it on in a window's menu (3D).").arg(model->name, runtimeName);
    }
    return Video3d::setupNeed(QJsonObject::fromVariantMap(m_settings->video3d())).title + QStringLiteral(": open 3D setup.");
}

QString Video3dSetup::needs() const
{
    return Video3d::setupNeed(QJsonObject::fromVariantMap(m_settings->video3d())).title;
}

QString Video3dSetup::needsHow() const
{
    return Video3d::setupNeed(QJsonObject::fromVariantMap(m_settings->video3d())).setup;
}

void Video3dSetup::setRuntime(const QString &id)
{
    if (runtimeFromId(id)) {
        m_settings->setVideo3dOption(QStringLiteral("runtime"), id);
    }
}

void Video3dSetup::setCard(const QString &id)
{
    const DepthCard card = depthCardFromId(id);
    m_settings->setVideo3dOption(QStringLiteral("device"), depthCardId(card));
    // The runtime with it: one that runs on that card (TensorRT chosen for the headset's NVIDIA card, OpenVINO for an
    // Intel second card), so what the sheet shows in use is what runs.
    const App::GpuDevice *device = card == DepthCard::Second && m_gpu.secondCard() ? m_gpu.secondCard() : m_gpu.gpu();
    const Runtime runtime = runtimeOn(device);
    if (runtimeId(runtime) != chosenRuntime() && status(runtime).available) {
        m_settings->setVideo3dOption(QStringLiteral("runtime"), runtimeId(runtime));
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
