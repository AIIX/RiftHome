<!--
SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
SPDX-License-Identifier: CC-BY-4.0
-->

# Troubleshooting

## No picture in the headset

The headset can serve one VR runtime at a time.

1. **Another VR program holds it.** SteamVR (`vrserver`, `vrcompositor`) or another RiftLinux session
   (`monado-service`) is running. Quit it (do not just kill it), then start Rift Home again. Starting from the desktop's
   menu checks for these and tells you in a desktop notification.
2. **You started from the desktop and it was asleep or locked.** Wake and unlock the desktop, then start again.
3. **The runtime is not running or did not start.** The monitor's status page in the login-screen session says "Starting",
   "Running", "Stopped" or "Did not start". If it says "Did not start", check that RiftLinux 0.1.8 or newer is
   installed and that the headset works there (see [RiftLinux's documentation](https://github.com/AIIX/RiftLinux)).
4. **SteamVR started while Rift Home was running.** In the login-screen session Rift Home steps aside and gives
   SteamVR the headset. The status says "SteamVR has the headset". When SteamVR ends, Rift Home takes the headset back.
   Started from the desktop, Rift Home closes and the desktop says so: "SteamVR took the headset. Rift Home closed."
   Start it again from the app menu after you leave SteamVR.

## A password or wallet prompt

An app asks for the password of the wallet or keyring. In Rift Home's session the login unlocks it. If a prompt still
shows, your login did not unlock the wallet (for example after an automatic login with no password). Enter the
wallet's password with the virtual keyboard. Settings has its own prompt for system changes ("Password required"),
which asks for an administrator's password.

## An app does not open, or opens on the monitor

- Press the app's icon once and wait a moment. A big app (Steam, a browser) takes time. If the window never opens,
  look in the log (see below).
- An app that is already running on the desktop may hand your request to that copy, which then opens on the desktop. Close it on the
  desktop first. This matters most for Firefox and Chromium with "Use my own app data".
- Start apps from Home. An app started from a terminal on the desktop opens on the desktop, not in Rift Home.
- On the login-screen session, the monitor shows a status page with a Terminal button. Start the app from there to
  see its error.

## HDR looks wrong

- Check that the video is HDR and that you play it in Firefox or mpv ([Apps](apps.md)).
- In Firefox on NVIDIA, hardware decoding needs the `nvidia-vaapi-driver` package and `nvidia-drm.modeset=1`.
- In mpv, a film that looks far too bright was played without the film's own metadata. Start it from Home, or give
  mpv `--target-colorspace-hint=yes --target-colorspace-hint-mode=source`.
- The runtime does the HDR mapping, from RiftLinux 0.1.8 or newer.
- Stremio's own player is SDR: use its external player with mpv for HDR (see [Apps](apps.md#stremio)).

## Everything looks blurry

Fit the headset with the lens test: **Settings, Display & Room, Lenses, Adjust**. Move the headset up and down until
the cross's horizontal lines are clear, then use the lens slider until its vertical lines are clear
([Settings](settings.md#lenses)).

## Text is too small or too big

Change **Apps' scale** under Settings, Display & Room, Sharpness. Open apps change at once. A Chromium-based browser
changes after you restart it. Steam and other X11 apps use **Older apps, Size** and change at their next start. You can
also scale a single window with the scale handle in its bottom-right corner, or bring a window nearer with the grip
and thumbstick.

## Chromium's WebXR does not start

- Use a browser Rift Home started from Home. One that was already running on the desktop has no WebXR set up.
- A Snap browser cannot reach the runtime. Use the Flatpak or the package from your distribution.
- Quit the browser fully and start it again from Home. It keeps its scale and its WebXR setup from its start.
- Check that RiftLinux's runtime is running (the monitor's status page says "Running").

## Slowly growing memory with NVIDIA's driver 615

With NVIDIA's driver 615, Rift Home's memory grows by about 0.6 MB a minute while videos play and stops when no
video plays. The NVIDIA driver setting `__GL_4718a5=0` stops it. Set it before Rift Home and the runtime start, for
example with the line `__GL_4718a5=0` in `/etc/environment` (read at every login), then log in again.

## Flatpak apps stutter after an NVIDIA driver update

Flatpak apps use an NVIDIA graphics card only through the Flatpak extension for the exact driver version your system
runs. After a driver update without it, they draw on the processor instead: slowly, and in the headset the whole view
can judder while such an app updates. Rift Home checks this when it starts and shows a notification, "NVIDIA driver for
Flatpak apps", with the command to run. For driver 620.85.02 and apps in your user installation it is:

```sh
flatpak install --user flathub org.freedesktop.Platform.GL.nvidia-620-85-02 org.freedesktop.Platform.GL32.nvidia-620-85-02
```

For apps in the system installation, leave out `--user`. Then quit and start those apps again. After
each NVIDIA driver update, `flatpak update` (and `flatpak --user update`) installs the matching extension.

## 3D video does not start

- **A 2D video stays flat.** The 3D button's notice in the headset names what is missing, and Settings, Display &
  Room, 2D video in 3D says the same in amber (the 3D setup sheet shows it at its top). "No depth model selected":
  press Use on a downloaded model there (download one first). "<model> is not downloaded": download it again, or press
  Use on another model. "No runtime selected": choose a runtime there. "OpenVINO is not available" (or TensorRT, ONNX
  Runtime): install it, or choose another runtime. 3D films play in 3D without any setup.
- **TensorRT is greyed out.** TensorRT needs an NVIDIA graphics card and TensorRT 11 (`libnvinfer` and
  `libnvonnxparser`, version 11) on the system's library path. Install it from your distribution's packages or from
  NVIDIA's TensorRT download. If you use NVIDIA's archive, add its `lib` folder to a file in `/etc/ld.so.conf.d` and
  run `sudo ldconfig`.
- **"TensorRT's builder libraries are not on the system's library path".** NVIDIA's archive contains libraries that
  can only be found by their file names. Link them into `/usr/lib`, replacing `/opt/tensorrt` with your TensorRT
  folder:

  ```sh
  sudo ln -s /opt/tensorrt/lib/libnvinfer_builder_resource_*.so.11.* /usr/lib/
  ```

- **ONNX Runtime is greyed out, or the sheet says it runs on the CPU.** Install ONNX Runtime 1.17 or newer with
  graphics card support. On Arch and CachyOS, that is `onnxruntime-cuda` for an NVIDIA card, which also needs cuDNN
  (the `cudnn` package). A build without graphics card support runs on the processor and is far too slow for video.
- **OpenVINO is greyed out.** Install OpenVINO 2023.1 or newer with its graphics plugin (on Arch and CachyOS, the
  `openvino` and `openvino-intel-gpu-plugin` packages) and the card's Vulkan driver (`vulkan-intel`).
- **The first start takes about a minute.** TensorRT prepares a model for your graphics card the first time it uses
  it. The result is kept in `~/.cache/rift-home/video3d`, so later starts take seconds.
- **The 3D effect looks coarse.** A faster graphics card gives finer depth: Rift Home gives the model a smaller
  picture when the card needs it to keep in step with the video. Use TensorRT on an NVIDIA card, a smaller model (Depth
  Anything V2 Small), or run the model on a second dedicated graphics card (3D setup, Graphics card).
- **"A second card" is greyed out.** The second card needs its runtime (OpenVINO for an Intel Arc card, TensorRT or
  ONNX Runtime for NVIDIA, ONNX Runtime for AMD) and its Vulkan driver, which the row names (for example
  `vulkan-intel`). Until then the headset's card runs the model.
- **A download stops with "did not match the release".** The file was damaged in transfer or has changed on the
  server. Download it again, and if it keeps failing, choose another model.

## Logs and how to report a bug

Rift Home writes its logs to `~/.local/state/rift-home/logs/`. Settings, About shows the Rift Home version and, on
Arch, CachyOS, EndeavourOS and Manjaro, RiftLinux's version.

To report a bug, open an issue at [github.com/AIIX/RiftHome/issues](https://github.com/AIIX/RiftHome/issues) and say:

- what you did, what you expected and what happened;
- how you started Rift Home (login screen or desktop menu);
- the version of Rift Home (Settings, About) and of RiftLinux (Settings, About, or your package manager);
- your graphics card and driver;
- the newest file from `~/.local/state/rift-home/logs/`. Look it over first: it names your apps and files.

For problems that are about the headset itself (no tracking, a controller not found, a black screen even outside Rift
Home), look at RiftLinux's documentation and issues.
