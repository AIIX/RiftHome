<!--
SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
SPDX-License-Identifier: CC-BY-4.0
-->

# Rift Home

Rift Home is a VR desktop for Linux on the Oculus Rift CV1. Your apps open as windows in a room around you, and you
point, click, grab and move them with the Touch controllers.

## Features

- Ordinary Linux apps as windows in the room, moved, scaled, resized, tilted, curved, pinned or set to follow you.
- A Home launcher with search, a card for every running app, and a dock with the keyboard, notifications,
  screenshots, volume and the time.
- HDR video in Firefox and mpv, and cinema mode with the room dimmed: a 4K screen, a film in its own shape and in
  its own or vibrant colours.
- 3D films (side by side or top and bottom) played in 3D.
- 2D video converted to 3D with a depth model you download, on the headset's graphics card or a second one (NVIDIA,
  AMD or Intel Arc), through TensorRT, ONNX Runtime or OpenVINO depending on the card.
- Rooms around you: Rift Home's own, your own 360-degree panoramas and photos, or your desktop's wallpapers.
- A virtual keyboard that opens by itself when you click a text field, and notifications from your apps.
- Switching between Rift Home and other VR apps on RiftLinux's runtime, and WebXR in Chromium-based browsers.
- Steam and Linux games on a big screen, and game mode, which turns the Touch controllers into an Xbox 360
  controller. Proton VR games run without SteamVR.
- Recline for bed or sofa: your windows turn to where you look.
- A Settings app for Wi-Fi and wired network, Bluetooth, sound, the time, the room, the pointer and the controller
  buttons, with a lens test to fit the headset.
- Runs as its own login session or on top of your desktop, and starts when you put the headset on.

## Requirements

- Oculus Rift CV1 with Touch controllers and sensors
- RiftLinux 0.1.8 or newer
- Arch (CachyOS, EndeavourOS, Manjaro), Fedora 44 or later, or Ubuntu 26.10 for the packages (other distributions build
  from source)
- NVIDIA graphics with driver 615 or newer
- For 2D video in 3D (optional): TensorRT 11, ONNX Runtime 1.17 or newer with graphics card support, or OpenVINO 2023.1
  or newer

## Install

Install RiftLinux 0.1.8 or newer first, then download the package for your distribution from the releases page and run:

```
sudo pacman -U rift-home-<version>-1-x86_64.pkg.tar.zst
sudo dnf install ./rift-home-<version>-1.fc44.x86_64.rpm
sudo apt install ./rift-home_<version>-1_amd64.deb
```

The first line is for Arch, the second for Fedora, the third for Ubuntu.

Then choose "Rift Home" on the login screen, or start "Rift Home" from your desktop's app menu.

## Links

- Releases and source: https://github.com/AIIX/RiftHome
- Documentation: https://github.com/AIIX/RiftHome/tree/main/docs
- Getting started: https://github.com/AIIX/RiftHome/blob/main/docs/getting-started.md
- Troubleshooting: https://github.com/AIIX/RiftHome/blob/main/docs/troubleshooting.md
- What Rift Home runs on: https://github.com/AIIX/RiftHome/blob/main/docs/compatibility.md
