/*
 * SPDX-License-Identifier: Apache-2.0
 */

#include "interleave.h"

namespace cuslide::jpeg
{

__global__ static void interleave_kernel(
    const uint8_t* planes, size_t plane_size, uint32_t pitch, uint8_t* output, uint32_t width, uint32_t height)
{
    const uint32_t x = blockIdx.x * blockDim.x + threadIdx.x;
    const uint32_t y = blockIdx.y * blockDim.y + threadIdx.y;
    if (x >= width || y >= height)
    {
        return;
    }
    const uint8_t* source = planes + static_cast<size_t>(y) * pitch + x;
    uint8_t* pixel = output + (static_cast<size_t>(y) * width + x) * 3;
    pixel[0] = source[0];
    pixel[1] = source[plane_size];
    pixel[2] = source[2 * plane_size];
}

hipError_t interleave_planes(const uint8_t* planes,
                             size_t plane_size,
                             uint32_t pitch,
                             uint8_t* output,
                             uint32_t width,
                             uint32_t height,
                             hipStream_t stream)
{
    const dim3 block(32, 8);
    const dim3 grid((width + block.x - 1) / block.x, (height + block.y - 1) / block.y);
    interleave_kernel<<<grid, block, 0, stream>>>(planes, plane_size, pitch, output, width, height);
    return hipGetLastError();
}

} // namespace cuslide::jpeg
