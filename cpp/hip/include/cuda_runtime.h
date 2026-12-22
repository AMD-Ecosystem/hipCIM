/*
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * The CUDA runtime names cuCIM uses, mapped to HIP.
 *
 * This directory is on the include path of a HIP build only.
 */
#pragma once

#include <hip/hip_runtime_api.h>

using cudaError_t = hipError_t;
using cudaStream_t = hipStream_t;

// An enumeration of our own rather than hipMemoryType, which has more members
// than a switch over the CUDA one handles.
enum cudaMemoryType
{
    cudaMemoryTypeUnregistered = 0,
    cudaMemoryTypeHost = 1,
    cudaMemoryTypeDevice = 2,
    cudaMemoryTypeManaged = 3
};

struct cudaPointerAttributes
{
    cudaMemoryType type;
    int device;
    void* devicePointer;
    void* hostPointer;
};

template <typename T>
cudaError_t cudaMallocHost(T** ptr, size_t size)
{
    return hipHostMalloc(reinterpret_cast<void**>(ptr), size, 0);
}

inline cudaError_t cudaPointerGetAttributes(cudaPointerAttributes* attributes, const void* ptr)
{
    *attributes = {};
    hipPointerAttribute_t hip_attributes{};
    const hipError_t status = hipPointerGetAttributes(&hip_attributes, ptr);
    if (status != hipSuccess)
    {
        return status;
    }
    attributes->device = hip_attributes.device;
    attributes->devicePointer = hip_attributes.devicePointer;
    attributes->hostPointer = hip_attributes.hostPointer;
    switch (hip_attributes.type)
    {
    case hipMemoryTypeUnregistered:
        attributes->type = cudaMemoryTypeUnregistered;
        return hipSuccess;
    case hipMemoryTypeHost:
        attributes->type = cudaMemoryTypeHost;
        return hipSuccess;
    case hipMemoryTypeDevice:
        attributes->type = cudaMemoryTypeDevice;
        return hipSuccess;
    case hipMemoryTypeManaged:
        attributes->type = cudaMemoryTypeManaged;
        return hipSuccess;
    default:
        return hipErrorInvalidValue;
    }
}

#define cudaSuccess hipSuccess
#define cudaErrorInvalidValue hipErrorInvalidValue
#define cudaErrorMemoryAllocation hipErrorOutOfMemory
#define cudaGetErrorString hipGetErrorString
#define cudaGetLastError hipGetLastError

#define cudaGetDevice hipGetDevice
#define cudaGetDeviceCount hipGetDeviceCount

#define cudaStreamDefault hipStreamDefault
#define cudaStreamNonBlocking hipStreamNonBlocking
#define cudaStreamCreateWithFlags hipStreamCreateWithFlags
#define cudaStreamDestroy hipStreamDestroy
#define cudaStreamSynchronize hipStreamSynchronize

#define cudaMalloc hipMalloc
#define cudaMallocPitch hipMallocPitch
#define cudaMallocManaged hipMallocManaged
#define cudaFree hipFree
#define cudaFreeAsync hipFreeAsync
#define cudaFreeHost hipHostFree

#define cudaMemcpy hipMemcpy
#define cudaMemcpyAsync hipMemcpyAsync
#define cudaMemcpy2D hipMemcpy2D
#define cudaMemcpyHostToDevice hipMemcpyHostToDevice
#define cudaMemcpyDeviceToHost hipMemcpyDeviceToHost
#define cudaMemcpyDeviceToDevice hipMemcpyDeviceToDevice
#define cudaMemset hipMemset
#define cudaMemset2D hipMemset2D
