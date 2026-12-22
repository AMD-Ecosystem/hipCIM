/*
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <cstddef>
#include <cstdint>

#include <hip/hip_runtime.h>

namespace cuslide::jpeg
{

/// Interleaves three planes, `plane_size` bytes apart in `planes`, into packed 3-byte pixels on `stream`.
hipError_t interleave_planes(const uint8_t* planes,
                             size_t plane_size,
                             uint32_t pitch,
                             uint8_t* output,
                             uint32_t width,
                             uint32_t height,
                             hipStream_t stream);

} // namespace cuslide::jpeg
