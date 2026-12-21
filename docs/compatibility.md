<!--
SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
SPDX-License-Identifier: CC-BY-4.0
-->

# What Rift Home runs on

This page lists the hardware, drivers, distributions and apps Rift Home runs on, and the settings that matter for
each.

## Hardware

- **Oculus Rift CV1 with Touch controllers and sensors.**
- **NVIDIA graphics** with driver 615 and newer.
- **RiftLinux's OpenXR runtime.** Rift Home is made for it.

## RiftLinux

- **RiftLinux 0.1.8 or newer.** HDR layers, frosted glass, app switching, the start of the runtime and starting Rift
  Home when you put the headset on (Settings, Power, Headset) are RiftLinux's, and Rift Home uses them.
- Close SteamVR and other VR runtimes before starting Rift Home. One runtime at a time owns the headset.

## Graphics driver

- **NVIDIA driver 615 and newer.** [Troubleshooting](troubleshooting.md) has the settings for long video
  sessions.

## Apps

- **Chromium and Chromium-based browsers** run WebXR in Rift Home. For a browser that Rift Home starts, Chromium's
  system-call filter (seccomp) is off, because NVIDIA's graphics driver, which Chromium starts in its XR process,
  needs a call the filter refuses. The browser's other sandbox stays on.
- **Chromium's scale** is set when the browser starts. After changing "Apps' scale", restart the browser to apply it.
- **Stremio** plays HDR through its external player with mpv (see [Apps](apps.md#stremio)).
- **Browsers from Flathub** (for example `org.chromium.Chromium`) run WebXR. Use the Flathub build rather than a Snap
  browser.
- **The colour buttons (Original and Vibrant)** appear on mpv's cinema screen, next to the row of shapes.
- **Proton VR games** started from Rift Home run through xrizer, found the way RiftLinux finds it
  (`RIFT_HOME_XRIZER`, then `riftlinux-setup xrizer path`, then `/opt/xrizer`).
- **Game mode** needs access to `/dev/uinput`, which Steam's udev rules give to the user at the computer.

## 3D video

Rift Home converts 2D video to 3D with a depth model.

- **Graphics cards.** An NVIDIA RTX 5070 Ti with TensorRT 11.5 or ONNX Runtime 1.29 (CUDA) estimates the depth of a
  picture in 3 to 7 ms. An Intel Arc A770 as a second card with OpenVINO 2026.5 takes about 10 ms. On a slower card
  the model gets a smaller picture to keep up.
- **Depth and look.** Depth is Low, Moderate (the default) or High, where objects stand well out of the screen. Look
  is Classic or Rounder.
- **One video per window.** The window's main video is shown in 3D.
- **Per window.** 3D stays on for a window until the window closes. A new window starts in 2D.
- **3D films in mpv.** mpv's controls, messages and subtitles step aside while a 3D film plays in 3D, and the trigger
  or A pauses and plays it.
- **3D setup.** The 3D button and Settings name anything still missing: "No depth model selected", "No runtime
  selected", "<runtime> is not available" or "<model> is not downloaded".
- **Second card.** A second dedicated graphics card (NVIDIA, AMD or Intel Arc) can run the depth model and leave the
  headset's card to the picture.

## Session and system

- **Wayland session.** Rift Home runs as a Wayland session, and X11 apps run through XWayland.
- **Packages** for Arch (and CachyOS, EndeavourOS, Manjaro), Fedora 44 and later and Ubuntu 26.10. Other
  distributions build from source, which needs wlroots 0.20, Qt 6.11 and wayland-protocols 1.49. See the
  [README](../README.md).
- **Keyboards.** The virtual keyboard has a US layout. A physical keyboard uses the layout your system is set to.

## Known issues

These come from other software. Each has a workaround.

- **NVIDIA driver 615: memory grows slowly while videos play.** Rift Home's memory grows by about 0.6 MB a minute
  during video playback and stops when no video plays. Set the environment variable `__GL_4718a5=0` before Rift Home
  and the runtime start, for example with a line in `/etc/environment`, then log in again. See
  [Troubleshooting](troubleshooting.md#slowly-growing-memory-with-nvidias-driver-615).
- **Flatpak apps stutter after an NVIDIA driver update.** Flatpak apps use an NVIDIA card only through the Flatpak
  extension for the exact driver version. Without it they draw on the processor, and the view can judder. Rift Home
  shows a notification with the command to install the extension, and `flatpak update` installs it after each driver
  update. See [Troubleshooting](troubleshooting.md#flatpak-apps-stutter-after-an-nvidia-driver-update).
- **Chromium's WebXR runs with Chromium's system-call filter (seccomp) off.** NVIDIA's graphics driver, which
  Chromium starts in its XR process, needs a call the filter refuses. The browser's other sandbox stays on, and only
  a Chromium-based browser that Rift Home starts is affected. Start the browser from Home.
- **A running Chromium keeps its scale until it is restarted.** After changing "Apps' scale", quit the browser and
  start it again from Home.
- **A Snap browser has no WebXR.** Snap confinement keeps the runtime out of reach. Use the Flatpak build from
  Flathub or your distribution's package.
- **Stremio's own player is SDR.** For HDR, play through its external player with mpv (see
  [Apps](apps.md#stremio)).
- **Firefox on NVIDIA needs two things for hardware-decoded HDR.** Install the `nvidia-vaapi-driver` package and set
  `nvidia-drm.modeset=1`.
- **mpv shows a film far too bright when it plays without the film's own metadata.** Start it from Home, or give mpv
  `--target-colorspace-hint=yes --target-colorspace-hint-mode=source`.
- **SteamVR or another VR runtime holds the headset.** One runtime at a time owns the headset. Quit the other
  program, then start Rift Home. See [Troubleshooting](troubleshooting.md#no-picture-in-the-headset).
- **TensorRT's builder libraries are not found on some installs.** NVIDIA's TensorRT archive has libraries that are
  found only by file name. Link them into `/usr/lib`; see [Troubleshooting](troubleshooting.md#3d-video-does-not-start).
- **ONNX Runtime without graphics card support runs on the processor,** which is far too slow for video. Install a
  build with CUDA or another graphics card provider (`onnxruntime-cuda` on Arch and CachyOS).
