<!--
SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
SPDX-License-Identifier: CC-BY-4.0
-->

# ONNX Runtime's C API headers

`include/`: ONNX Runtime 1.29's C API headers (`onnxruntime_c_api.h` and the two it includes; MIT, Copyright (c)
Microsoft Corporation), copied unchanged from its release (`include/onnxruntime/core/session/`). Rift Home is built
against them so that every build can use ONNX Runtime for its 3D video when the user has it installed; it loads
`libonnxruntime.so.1` only then, at run time, and never links to it. It asks for the C API of ONNX Runtime 1.17 and
uses nothing newer, so any ONNX Runtime from 1.17 on works.
