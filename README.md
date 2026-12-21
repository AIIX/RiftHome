<!--
SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
SPDX-License-Identifier: CC-BY-4.0
-->

# Rift Home

Rift Home is a VR desktop for Linux on the Oculus Rift CV1. It is a Wayland compositor that runs on
[RiftLinux](https://github.com/AIIX/RiftLinux)'s OpenXR runtime and shows your apps as windows in a room around
you. You point at them with the Touch controllers, move them with your hands, and start new ones from a Home
launcher.

![Rift Home in the headset: a browser, a terminal and Steam around you in a lake room at sunset, with the window menu, the virtual keyboard, the dock and a controller](docs/images/rift-home-view.png)

- Ordinary Linux apps (Wayland, and X11 through XWayland) as windows in the room, pointed at and clicked with the
  Touch controllers.
- Home: a launcher with a search field and a card for every running app.
- A dock with the keyboard, notifications, screenshots, volume, the time and the network.
- Windows you grab and move, make nearer or farther, scale, resize, tilt, curve, pin, lock in place or let follow you.
- Films and video on a 4K cinema screen, in HDR and in 3D, and WebXR in Chromium ([Films and video](#films-and-video)).
- Rooms around you: Rift Home's own, your own 360-degree panoramas and photos, or your desktop's wallpapers.
- A virtual keyboard that opens by itself under the window you type into.
- Notifications from your apps, shown in the room.
- Switching between Rift Home and other VR apps that use the same runtime.
- Rift Home starting by itself when you put the headset on (Settings, Power, Headset).
- Steam and Linux games on a big screen, with the Touch controllers as an Xbox controller ([Games](#games)).
- Recline for bed or sofa: your windows turn to where you look, above you when you lie back.
- A Settings app for Wi-Fi and wired network, Bluetooth, sound, the time, the look of the room, the controller buttons
  (one button or two pressed together) and power, with a lens test to fit the headset.

## Films and video

Watch films and video in VR on a 4K cinema screen, in HDR and in 3D.

- **Cinema mode.** Any window becomes one large 4K screen with the rest of the room dimmed. A film in mpv fills the
  screen in its own shape, with no black bars. Shape buttons switch between Original, 4:3, IMAX film (1.43:1), 16:9,
  1.85:1, IMAX (1.90:1), 2:1 and Scope (2.39:1).
- **HDR.** HDR10 and HLG video play in HDR in Firefox and mpv. With HDR10+ and Dolby Vision films in mpv, the headset
  follows the brightness of every scene from the film's own metadata.
- **Vibrant colours.** One button on mpv's cinema screen makes blues, greens and eye colours more vivid. Skin tones,
  brightness and HDR stay exactly as they are.
- **3D films.** Side-by-side and top-and-bottom films are detected automatically, and each eye gets its own picture.
  A full-size 3D film fills its window at its own shape. No setup.
- **2D video in 3D.** Any video, from YouTube in Firefox to a film in mpv, plays in 3D with a depth model you
  download. It runs on your graphics card, or on a second card when one is installed (NVIDIA, AMD or Intel Arc),
  through TensorRT, ONNX Runtime or OpenVINO.
- **mpv and Stremio.** mpv started from Rift Home shows HDR from the film's own metadata, and so does Stremio's
  external player in mpv.
- **WebXR in Chromium.** Chromium, Chrome and Brave started from Rift Home run WebXR pages on RiftLinux's runtime,
  with no flags to set. Flathub's Chromium works too.

## Games

Play your Steam and Linux games on a big screen in VR, with the Touch controllers as your gamepad.

- **Flat-screen games.** Steam, Proton and native Linux games run as windows. A full-screen game opens in 4K in front
  of you.
- **Cinema mode.** Put a game on one large screen with the rest of the room dimmed.
- **Game mode.** One button on the dock turns the Touch controllers into an Xbox 360 controller for any game with
  gamepad support. Hold the left menu button for one second to go back to pointing. The full button map is in
  [Controllers](docs/controllers.md#game-mode).
- **VR games.** Proton VR games started from Rift Home run through xrizer, without SteamVR. Rift Home finds xrizer the
  same way RiftLinux does.

## Requirements

- An Oculus Rift CV1 with its Touch controllers and sensors.
- [RiftLinux](https://github.com/AIIX/RiftLinux) 0.1.8 or newer, installed and working.
- A 64-bit Linux computer. There are packages for Arch (and CachyOS, EndeavourOS, Manjaro), Fedora 44 and later and
  Ubuntu 26.10; other distributions build from source.
- NVIDIA graphics with driver 615 or newer.
- For game mode: access to `/dev/uinput`, which Steam's udev rules give to the user at the computer.
- For 2D video in 3D (optional): TensorRT 11 (NVIDIA), ONNX Runtime 1.17 or newer with graphics card support
  (NVIDIA or AMD), or OpenVINO 2023.1 or newer (Intel Arc). It runs on the headset's graphics card, or on a second
  dedicated card when one is installed ([Settings](docs/settings.md#3d-video)).

[Getting started](docs/getting-started.md) has the details.

## Install

Install RiftLinux 0.1.8 or newer first. Then download the package for your distribution from the
[releases page](https://github.com/AIIX/RiftHome/releases) and install it.

Arch, CachyOS, EndeavourOS and Manjaro:

```sh
sudo pacman -U rift-home-<version>-1-x86_64.pkg.tar.zst
```

Fedora 44 and later:

```sh
sudo dnf install ./rift-home-<version>-1.fc44.x86_64.rpm
```

Ubuntu 26.10:

```sh
sudo apt install ./rift-home_<version>-1_amd64.deb
```

### From source

You need a C++20 compiler, CMake 3.25 or later, Ninja and the following development packages:

- Qt 6.11 or later: Core, Gui, DBus and Test, plus Quick, QuickControls2 and Network for the Settings app
- wlroots 0.20
- wayland-server and wayland-client
- wayland-protocols 1.49 or later
- xkbcommon
- libdrm
- pixman
- OpenXR (the loader and headers)
- Vulkan (the loader and headers) and `glslc` (shaderc), for the shaders
- zlib, for reading 3D rooms (`.riftroom` packages)
- polkit's agent library (polkit-agent-1), for the password prompt in Settings
- xcb, for one of the test tools (optional)
- Doxygen, for the API documentation (optional)

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
ninja -C build
ctest --test-dir build
```

Then install it as the package does (the programs, the login screen's session, the menu entry, the controller
models and rooms):

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DCMAKE_INSTALL_PREFIX=/usr
sudo cmake --install build
```

Use the `/usr` prefix: login screens look for sessions in `/usr/share/wayland-sessions`.

## First start

Log out and choose "Rift Home" on the login screen, or start "Rift Home" from your desktop's app menu. Put the
headset on. [Getting started](docs/getting-started.md) walks through the first minutes.

## Known issues

- **NVIDIA driver 615: memory grows slowly while videos play.** Rift Home's memory grows by about 0.6 MB a minute during
  video playback and stops when no video plays. Setting `__GL_4718a5=0` for the session stops it. See
  [Troubleshooting](docs/troubleshooting.md#slowly-growing-memory-with-nvidias-driver-615).
- **Flatpak apps stutter after an NVIDIA driver update.** Flatpak apps need the Flatpak extension for the exact driver
  version, and draw on the processor without it. Install the matching extension. See
  [Troubleshooting](docs/troubleshooting.md#flatpak-apps-stutter-after-an-nvidia-driver-update).
- **Chromium's WebXR runs with Chromium's system-call filter (seccomp) off.** NVIDIA's driver needs a call the filter
  refuses in Chromium's XR process. See [What Rift Home runs on](docs/compatibility.md#known-issues).
- **A Snap browser has no WebXR.** Snap confinement keeps the runtime out of reach. Use the Flatpak or your
  distribution's package.
- **Stremio's own player is SDR.** For HDR, play through its external player with mpv.

The full list is in [What Rift Home runs on](docs/compatibility.md#known-issues).

## Documentation

- [Documentation index](docs/README.md)
- [Getting started](docs/getting-started.md)
- [Using Rift Home](docs/using-rift-home.md)
- [Controllers](docs/controllers.md)
- [Settings](docs/settings.md)
- [Apps](docs/apps.md)
- [Troubleshooting](docs/troubleshooting.md)
- [What Rift Home runs on](docs/compatibility.md)

## Getting help

Open an issue at [github.com/AIIX/RiftHome/issues](https://github.com/AIIX/RiftHome/issues). Say what you did, what
you expected and what happened, and attach the newest log from `~/.local/state/rift-home/logs/`. For problems with
the headset itself (no picture, tracking, controllers not found) look at RiftLinux's documentation first.
[Troubleshooting](docs/troubleshooting.md) says what to include.

## Licence

The code is licensed under the Apache License 2.0. The documentation and artwork (the controller models and the icon)
are licensed under Creative Commons Attribution 4.0 International. The files in `third_party/` are licensed under the
Boost Software License 1.0. See [LICENSE](LICENSE), [NOTICE](NOTICE) and the texts in [LICENSES/](LICENSES/).
