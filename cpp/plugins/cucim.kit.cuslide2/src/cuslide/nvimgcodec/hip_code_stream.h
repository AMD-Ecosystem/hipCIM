/*
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <nvimgcodec.h>

namespace cuslide2::nvimgcodec
{

/// The rocJPEG decoder of one TIFF directory on one GPU, and the GPU memory it decodes into.
struct GpuTileDecoder;

} // namespace cuslide2::nvimgcodec

/// Where the pixels of one TIFF directory are and how they are stored. A strip is a tile as wide as the image.
struct nvimgcodecCodeStream
{
    nvimgcodecCodeStream();
    ~nvimgcodecCodeStream();

    int fd = -1; ///< Owned by the stream of the whole file.
    bool owns_fd = false;
    uint64_t file_size = 0;

    std::string unsupported; ///< Why the pixels cannot be decoded; empty if they can.
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t tile_width = 0;
    uint32_t tile_height = 0;
    bool is_tiled = false;
    uint16_t samples_per_pixel = 1;
    uint16_t bytes_per_sample = 1;
    uint16_t compression = 1;
    uint16_t photometric = 0;
    uint16_t predictor = 1;
    bool is_planar = false; ///< Each tile has the samples of one channel.
    bool swap_bytes = false;
    uint8_t background = 0; ///< Value of tiles that are not in the file.
    std::vector<uint8_t> jpeg_tables;
    std::vector<uint64_t> offsets;
    std::vector<uint64_t> byte_counts;

    std::mutex gpu_mutex;
    std::map<int, std::unique_ptr<cuslide2::nvimgcodec::GpuTileDecoder>> gpu_decoders; ///< By HIP device.
};
