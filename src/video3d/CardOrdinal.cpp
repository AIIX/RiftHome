// SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
// SPDX-License-Identifier: Apache-2.0
#include "video3d/DepthRunner.hpp"

#include <QList>
#include <QRegularExpression>

#include <dlfcn.h>

/*!
 * A card's place in CUDA's and HIP's own lists, found by its PCI address (Vulkan's, GpuDevice::pci): their device
 * numbers are their own order (CUDA's, the fastest first), not the system's.
 */
namespace RiftHome::Video3d
{
namespace
{

//! The device of @p count whose PCI bus id (@p busId(text, length, device)) is @p pci (case and leading zeros aside).
template<typename BusId>
int find(const QString &pci, int count, BusId busId)
{
    const auto parts = [](const QString &address) {
        // domain:bus:device.function, hexadecimal
        QList<qulonglong> values;
        for (const QString &part : address.toLower().split(QRegularExpression(QStringLiteral("[:.]")))) {
            bool ok = false;
            values << part.toULongLong(&ok, 16);
            if (!ok) {
                return QList<qulonglong>();
            }
        }
        return values;
    };
    const QList<qulonglong> wanted = parts(pci);
    if (wanted.size() != 4) {
        return -1;
    }
    for (int device = 0; device < count; ++device) {
        char text[32] = {};
        if (busId(text, int(sizeof text) - 1, device) && parts(QString::fromLatin1(text)) == wanted) {
            return device;
        }
    }
    return -1;
}

} // namespace

int cudaOrdinal(const QString &pci)
{
    if (pci.isEmpty()) {
        return 0;
    }
    void *library = dlopen("libcuda.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!library) {
        return -1;
    }
    using Init = int (*)(unsigned);
    using Count = int (*)(int *);
    using Get = int (*)(int *, int);
    using BusId = int (*)(char *, int, int);
    const auto init = reinterpret_cast<Init>(dlsym(library, "cuInit"));
    const auto count = reinterpret_cast<Count>(dlsym(library, "cuDeviceGetCount"));
    const auto get = reinterpret_cast<Get>(dlsym(library, "cuDeviceGet"));
    const auto busId = reinterpret_cast<BusId>(dlsym(library, "cuDeviceGetPCIBusId"));
    int devices = 0;
    if (!init || !count || !get || !busId || init(0) != 0 || count(&devices) != 0) {
        return -1;
    }
    return find(pci, devices, [&](char *text, int length, int ordinal) {
        int device = 0;
        return get(&device, ordinal) == 0 && busId(text, length, device) == 0;
    });
}

void cudaBlockingSync(int ordinal)
{
    void *library = dlopen("libcuda.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!library || ordinal < 0) {
        return;
    }
    using Init = int (*)(unsigned);
    using Get = int (*)(int *, int);
    using SetFlags = int (*)(int, unsigned);
    const auto init = reinterpret_cast<Init>(dlsym(library, "cuInit"));
    const auto get = reinterpret_cast<Get>(dlsym(library, "cuDeviceGet"));
    const auto setFlags = reinterpret_cast<SetFlags>(dlsym(library, "cuDevicePrimaryCtxSetFlags_v2"));
    int device = 0;
    if (init && get && setFlags && init(0) == 0 && get(&device, ordinal) == 0) {
        setFlags(device, 0x04); // CU_CTX_SCHED_BLOCKING_SYNC (before the context starts; once it runs, as it is)
    }
}

int hipOrdinal(const QString &pci)
{
    if (pci.isEmpty()) {
        return 0;
    }
    void *library = nullptr;
    for (const char *name : {"libamdhip64.so.6", "libamdhip64.so.7", "libamdhip64.so"}) {
        if ((library = dlopen(name, RTLD_NOW | RTLD_LOCAL))) {
            break;
        }
    }
    if (!library) {
        return -1;
    }
    using Count = int (*)(int *);
    using BusId = int (*)(char *, int, int);
    const auto count = reinterpret_cast<Count>(dlsym(library, "hipGetDeviceCount"));
    const auto busId = reinterpret_cast<BusId>(dlsym(library, "hipDeviceGetPCIBusId"));
    int devices = 0;
    if (!count || !busId || count(&devices) != 0) {
        return -1;
    }
    return find(pci, devices, [&](char *text, int length, int device) {
        return busId(text, length, device) == 0;
    });
}

} // namespace RiftHome::Video3d
