// SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
// SPDX-License-Identifier: Apache-2.0
#pragma once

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
    //! {id, name, available, detail (why not, when not available), caution (the detail is a warning)}
    Q_PROPERTY(QVariantList runtimes READ runtimes NOTIFY changed)
    //! {id, name, bytes, license, source, note, downloaded, downloading, progress (0..1), error}
    Q_PROPERTY(QVariantList models READ models NOTIFY changed)
    //! What to know before turning it on: {level ("warning" or "info"), text}
    Q_PROPERTY(QVariantList notices READ notices NOTIFY changed)
    //! A runtime chosen that is available and its model downloaded: the windows offer 3D.
    Q_PROPERTY(bool ready READ ready NOTIFY changed)
    //! One line for Display's row.
    Q_PROPERTY(QString summary READ summary NOTIFY changed)

public:
    explicit Video3dSetup(RiftSettings *settings, QObject *parent = nullptr);
    ~Video3dSetup() override;

    QVariantList runtimes() const;
    QVariantList models() const;
    QVariantList notices() const;
    bool ready() const;
    QString summary() const;

    //! The runtimes looked for again (one installed since).
    Q_INVOKABLE void refresh();
    Q_INVOKABLE void setRuntime(const QString &id);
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

    RiftSettings *m_settings;
    QNetworkAccessManager m_network;
    Video3d::RuntimeStatus m_tensorRt;
    Video3d::RuntimeStatus m_onnxRuntime;
    std::map<QString, std::unique_ptr<Download>> m_downloads;
    std::map<QString, QString> m_errors; //!< a model's last download's failure
};

} // namespace RiftHome::Settings
