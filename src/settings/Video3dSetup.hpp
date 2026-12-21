// SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "app/GpuProfile.hpp"
#include "video3d/Video3d.hpp"

#include <QCryptographicHash>
#include <QFile>
#include <QNetworkAccessManager>
#include <QObject>
#include <QPointer>
#include <QVariantList>

#include <map>
#include <memory>

class QNetworkReply;

namespace RiftHome::Settings
{

class RiftSettings;

/*!
 * Display's 3D setup: the runtimes found here (TensorRT on NVIDIA cards, ONNX Runtime anywhere) and the depth models
 * offered, downloaded from their makers' release (each kept only when its checksum matches), with what the user
 * should know before expecting much (a CPU too slow for video, a model's guesses not a real 3D film).
 */
class Video3dSetup : public QObject
{
    Q_OBJECT
    //! {id, name, available, detail (why not, when not available), caution (the detail is a warning)}: available on the
    //! card the model runs on (TensorRT only on NVIDIA's, OpenVINO only on Intel's).
    Q_PROPERTY(QVariantList runtimes READ runtimes NOTIFY changed)
    //! The runtime the model runs through on that card: the one chosen when it runs there, else the card's own.
    Q_PROPERTY(QString runtimeInUse READ runtimeInUse NOTIFY changed)
    //! The graphics cards the depth model can run on, as runtimes': the headset's, and a second dedicated one (Vulkan's
    //! names; none: not available, and why).
    Q_PROPERTY(QVariantList cards READ cards NOTIFY changed)
    //! {id, name, bytes, license, source, note, downloaded, downloading, progress (0..1), error}
    Q_PROPERTY(QVariantList models READ models NOTIFY changed)
    //! What to know before turning it on: {level ("warning" or "info"), text}
    Q_PROPERTY(QVariantList notices READ notices NOTIFY changed)
    //! A runtime chosen that is available and its model downloaded: the windows offer 3D.
    Q_PROPERTY(bool ready READ ready NOTIFY changed)
    //! One line for Display's row (what is still needed, when not ready).
    Q_PROPERTY(QString summary READ summary NOTIFY changed)
    //! What 2D video in 3D still lacks, by name, at the top of the sheet (empty when ready; Video3d::setupNeed): "No depth
    //! model selected", "No runtime selected", ...; and what to do here.
    Q_PROPERTY(QString needs READ needs NOTIFY changed)
    Q_PROPERTY(QString needsHow READ needsHow NOTIFY changed)

public:
    explicit Video3dSetup(RiftSettings *settings, QObject *parent = nullptr);
    ~Video3dSetup() override;

    QVariantList runtimes() const;
    QString runtimeInUse() const;
    QVariantList cards() const;
    QVariantList models() const;
    QVariantList notices() const;
    bool ready() const;
    QString summary() const;
    QString needs() const;
    QString needsHow() const;

    //! The runtimes looked for again (one installed since).
    Q_INVOKABLE void refresh();
    Q_INVOKABLE void setRuntime(const QString &id);
    Q_INVOKABLE void setCard(const QString &id);
    Q_INVOKABLE void useModel(const QString &id);
    Q_INVOKABLE void download(const QString &id);
    Q_INVOKABLE void cancel(const QString &id);
    Q_INVOKABLE void remove(const QString &id);

Q_SIGNALS:
    void changed();

private:
    struct Download {
        QPointer<QNetworkReply> reply;
        std::unique_ptr<QFile> file;
        QCryptographicHash hash{QCryptographicHash::Sha256};
        size_t index = 0; //!< the model's file being downloaded
        qint64 received = 0; //!< of it
        qint64 done = 0; //!< of the files before it
    };
    //! The model's file @p d->index fetched (its part file).
    bool start(const QString &id, Download *d);
    void finish(const QString &id);
    QString chosenRuntime() const;
    QString chosenModel() const;
    const Video3d::RuntimeStatus &status(Video3d::Runtime runtime) const;
    //! The card the model runs on: the second card when chosen, there, and its runtime installed; else the headset's.
    const App::GpuDevice *cardInUse() const;
    //! The runtime it runs through on @p card (none: the one chosen).
    Video3d::Runtime runtimeOn(const App::GpuDevice *card) const;

    RiftSettings *m_settings;
    QNetworkAccessManager m_network;
    Video3d::RuntimeStatus m_tensorRt;
    Video3d::RuntimeStatus m_onnxRuntime;
    Video3d::RuntimeStatus m_openVino;
    App::GpuProfile m_gpu; //!< the cards (Vulkan's): the headset's, a second dedicated one
    std::map<QString, std::unique_ptr<Download>> m_downloads;
    std::map<QString, QString> m_errors; //!< a model's last download's failure
};

} // namespace RiftHome::Settings
