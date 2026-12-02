// SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
// SPDX-License-Identifier: Apache-2.0
/*
 * A stand-in for the CUDA toolkit's cuda_runtime_api.h, which TensorRT's headers include: only the CUDA types they use,
 * as CUDA declares them (the same handles as the CUDA driver's CUstream and CUevent). Rift Home builds without the CUDA
 * toolkit; it reaches the GPU through the driver's own library (libcuda.so.1), loaded at run time.
 */
#ifndef RIFT_HOME_CUDA_RUNTIME_API_STANDIN_H
#define RIFT_HOME_CUDA_RUNTIME_API_STANDIN_H

typedef struct CUstream_st *cudaStream_t;
typedef struct CUevent_st *cudaEvent_t;

#endif
