// SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
// SPDX-License-Identifier: Apache-2.0
#include "xr/LiveRoom.hpp"

#include <map>
#include <mutex>

namespace RiftHome::Xr
{

namespace
{

struct Kind {
    QString feature;
    LiveRoomMaker make;
};

struct Registry {
    std::mutex mutex;
    std::map<QString, Kind> kinds;
    QStringList features;
    std::vector<std::pair<QString, ExperimentalApp>> apps; //!< with their feature
};

Registry &registry()
{
    static Registry r; // on first use: sources register from static initialisers of any translation unit
    return r;
}

QString nameOf(const QString &path)
{
    return path.startsWith(QLatin1String("live:")) ? path.mid(5) : QString();
}

} // namespace

bool registerLiveRoom(const QString &name, const QString &feature, LiveRoomMaker make)
{
    std::lock_guard lock(registry().mutex);
    registry().kinds[name] = {feature, std::move(make)};
    return true;
}

bool registerExperimentalApp(const QString &feature, ExperimentalApp app)
{
    std::lock_guard lock(registry().mutex);
    registry().apps.emplace_back(feature, std::move(app));
    return true;
}

std::vector<ExperimentalApp> experimentalApps()
{
    std::lock_guard lock(registry().mutex);
    std::vector<ExperimentalApp> on;
    for (const auto &[feature, app] : registry().apps) {
        if (registry().features.contains(feature)) {
            on.push_back(app);
        }
    }
    return on;
}

void setExperimentalFeatures(const QStringList &features)
{
    std::lock_guard lock(registry().mutex);
    registry().features = features;
}

QStringList experimentalFeatures()
{
    std::lock_guard lock(registry().mutex);
    return registry().features;
}

bool isLiveRoom(const QString &path)
{
    return path.startsWith(QLatin1String("live:"));
}

bool liveRoomAvailable(const QString &path)
{
    std::lock_guard lock(registry().mutex);
    const auto it = registry().kinds.find(nameOf(path));
    return it != registry().kinds.end() && registry().features.contains(it->second.feature);
}

QString firstAvailableLiveRoom()
{
    std::lock_guard lock(registry().mutex);
    QStringList names;
    for (const auto &[name, kind] : registry().kinds) {
        if (registry().features.contains(kind.feature)) {
            names.append(name);
        }
    }
    names.sort();
    return names.isEmpty() ? QString() : QStringLiteral("live:") + names.first();
}

std::unique_ptr<LiveRoomSource> makeLiveRoom(const QString &path)
{
    LiveRoomMaker make;
    {
        std::lock_guard lock(registry().mutex);
        const auto it = registry().kinds.find(nameOf(path));
        if (it == registry().kinds.end() || !registry().features.contains(it->second.feature)) {
            return nullptr;
        }
        make = it->second.make;
    }
    return make ? make() : nullptr;
}

} // namespace RiftHome::Xr
