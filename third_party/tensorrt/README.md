<!--
SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
SPDX-License-Identifier: CC-BY-4.0
-->

# TensorRT's headers

`include/`: NVIDIA TensorRT 11.5's public headers (Apache-2.0, each file says so), copied unchanged from
https://github.com/NVIDIA/TensorRT at tag `v11.5` (`include/`). Rift Home is built against them so that every build
can use TensorRT for its 3D video when the user has TensorRT 11 installed; it loads TensorRT's libraries
(`libnvinfer.so.11`, `libnvonnxparser.so.11`) only then, at run time, and never links to them.

`cuda/cuda_runtime_api.h`: Rift Home's own stand-in for the CUDA toolkit's header of that name, which TensorRT's
headers include: only the two CUDA types they use (a stream and an event). Building Rift Home needs no CUDA toolkit.
