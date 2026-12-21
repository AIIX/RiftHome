// SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <QList>
#include <QString>
#include <QStringList>

namespace RiftHome::App
{

/*!
 * Flatpak apps use NVIDIA's graphics card only through the Flatpak extension for the very driver version the system
 * runs (org.freedesktop.Platform.GL.nvidia-620-85-02 for 620.85.02). After a driver update without it they draw on the
 * processor and hand Rift Home shared-memory pictures: slow, and in the headset a judder (Stremio, 2026-12). Checked as
 * RiftLinux's "riftlinux-setup check" does, with the same words, so a user sees one message.
 */
struct FlatpakInstallation {
    QString name; //!< "user" or "system"
    bool hasApps = false; //!< any app installed there (app/)
    QStringList nvidiaVersions; //!< the NVIDIA GL extensions installed there, as driver versions ("615.78.08")
};

struct FlatpakGlStatus {
    QString driver; //!< the loaded NVIDIA driver's version; empty: none
    QList<FlatpakInstallation> installations;

    //! The installations with apps when no installation has the extension for the driver (either one serves both).
    QList<FlatpakInstallation> missing() const;
    bool ok() const
    {
        return missing().isEmpty();
    }
    QString title() const; //!< "NVIDIA driver for Flatpak apps"
    QString message() const; //!< what is wrong and the command(s); when ok(), that it is fine
    QStringList commands() const; //!< one flatpak install command an installation with apps (--user for the user's)
};

//! The extension's id for @p driver: "org.freedesktop.Platform.GL.nvidia-620-85-02" (GL32 with @p gl32).
QString nvidiaGlExtensionId(const QString &driver, bool gl32 = false);

/*!
 * The status from the driver's version file and the two installations' folders (their runtime/ and app/). Defaults:
 * /sys/module/nvidia/version, ~/.local/share/flatpak, /var/lib/flatpak.
 */
FlatpakGlStatus flatpakGlStatus(const QString &driverVersionFile = QString(), const QString &userRoot = QString(),
                                const QString &systemRoot = QString());

} // namespace RiftHome::App
