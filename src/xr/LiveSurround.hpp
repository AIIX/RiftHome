// SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "xr/LiveRoom.hpp"

#include <QImage>

#include <array>
#include <optional>
#include <vector>

namespace RiftHome::Xr
{

/*!
 * The live view's glow: around a picture @p spanDegrees across (its height as its aspect), on a sphere's equirectangular
 * picture @p width wide (its middle the picture's), the colours at the picture's edges, each where its edge is, fading
 * out over about @p fadeDegrees to black. No shapes in it (no line in it can lean or bend against the picture), the
 * same however the picture is turned on its sphere's axis.
 */
QImage liveViewGlow(const QImage &picture, float spanDegrees, float fadeDegrees, int width);

} // namespace RiftHome::Xr
