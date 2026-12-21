// SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
// SPDX-License-Identifier: Apache-2.0
#include "app/FlatpakGl.hpp"

#include <QDir>
#include <QFile>

namespace RiftHome::App
{

namespace
{

const QString kGlPrefix = QStringLiteral("org.freedesktop.Platform.GL.nvidia-");

FlatpakInstallation installation(const QString &name, const QString &root)
{
    FlatpakInstallation inst;
    inst.name = name;
    inst.hasApps = !QDir(root + QStringLiteral("/app")).entryList(QDir::Dirs | QDir::NoDotAndDotDot).isEmpty();
    for (const QString &entry : QDir(root + QStringLiteral("/runtime")).entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
        if (entry.startsWith(kGlPrefix)) {
            inst.nvidiaVersions << entry.mid(kGlPrefix.size()).replace(QLatin1Char('-'), QLatin1Char('.'));
        }
    }
    inst.nvidiaVersions.sort();
    return inst;
}

} // namespace

QString nvidiaGlExtensionId(const QString &driver, bool gl32)
{
    return (gl32 ? QStringLiteral("org.freedesktop.Platform.GL32.nvidia-") : kGlPrefix) + QString(driver).replace(QLatin1Char('.'), QLatin1Char('-'));
}

QList<FlatpakInstallation> FlatpakGlStatus::missing() const
{
    // The extension for the driver in either installation serves both (as riftlinux-setup check counts it); missing,
    // every installation with apps needs it.
    QList<FlatpakInstallation> out;
    if (driver.isEmpty()) {
        return out;
    }
    for (const FlatpakInstallation &inst : installations) {
        if (inst.nvidiaVersions.contains(driver)) {
            return {};
        }
    }
    for (const FlatpakInstallation &inst : installations) {
        if (inst.hasApps) {
            out << inst;
        }
    }
    return out;
}

QString FlatpakGlStatus::title() const
{
    return QStringLiteral("NVIDIA driver for Flatpak apps");
}

QStringList FlatpakGlStatus::commands() const
{
    QStringList out;
    for (const FlatpakInstallation &inst : missing()) {
        out << QStringLiteral("flatpak install%1 flathub %2 %3")
                   .arg(inst.name == QLatin1String("user") ? QStringLiteral(" --user") : QString(), nvidiaGlExtensionId(driver), nvidiaGlExtensionId(driver, true));
    }
    return out;
}

QString FlatpakGlStatus::message() const
{
    const QList<FlatpakInstallation> wrong = missing();
    if (wrong.isEmpty()) {
        return QStringLiteral("Flatpak apps have the NVIDIA extension for %1.").arg(driver);
    }
    QStringList versions;
    for (const FlatpakInstallation &inst : installations) {
        for (const QString &v : inst.nvidiaVersions) {
            if (!versions.contains(v)) {
                versions << v;
            }
        }
    }
    versions.sort();
    QStringList where;
    for (const FlatpakInstallation &inst : wrong) {
        where << QStringLiteral("%1 installation").arg(inst.name);
    }
    const QString have = versions.isEmpty() ? QStringLiteral("no NVIDIA extension") : QStringLiteral("the NVIDIA extension for %1 only").arg(versions.join(QStringLiteral(", ")));
    return QStringLiteral("The NVIDIA driver is %1, but Flatpak apps have %2 (%3). They then draw without the graphics card (on the CPU, "
                          "slowly), and Flatpak VR apps or Steam may not start. Install the matching one: %4")
        .arg(driver, have, where.join(QStringLiteral(" and ")), commands().join(QStringLiteral("; ")));
}

FlatpakGlStatus flatpakGlStatus(const QString &driverVersionFile, const QString &userRoot, const QString &systemRoot)
{
    FlatpakGlStatus status;
    QFile version(driverVersionFile.isEmpty() ? QStringLiteral("/sys/module/nvidia/version") : driverVersionFile);
    if (version.open(QIODevice::ReadOnly)) {
        status.driver = QString::fromLatin1(version.readAll()).trimmed();
    }
    status.installations << installation(QStringLiteral("user"), userRoot.isEmpty() ? QDir::homePath() + QStringLiteral("/.local/share/flatpak") : userRoot)
                         << installation(QStringLiteral("system"), systemRoot.isEmpty() ? QStringLiteral("/var/lib/flatpak") : systemRoot);
    return status;
}

} // namespace RiftHome::App
