/*
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <cstdint>
#include <vector>

#include <rocjpeg/rocjpeg.h>

namespace cuslide::jpeg
{

/// Makes a HIP device current and restores the previous one at the end of the scope.
class ScopedHipDevice
{
public:
    explicit ScopedHipDevice(int device_id);
    ~ScopedHipDevice();
    ScopedHipDevice(const ScopedHipDevice&) = delete;
    ScopedHipDevice& operator=(const ScopedHipDevice&) = delete;

private:
    int previous_ = 0;
    bool changed_ = false;
};

/**
 * Decodes the JPEG tiles of one TIFF directory into interleaved RGB in GPU memory.
 *
 * Tiles that the hardware decoder does not support (progressive coding, for example) are decoded on the CPU by
 * libjpeg-turbo and uploaded, with a warning that names the reason. Any other failure throws.
 */
class RocJpegDecoder
{
public:
    struct Tile
    {
        uint32_t index; ///< Tile index in the TIFF directory, for messages.
        uint64_t offset; ///< Position of the JPEG stream in the file.
        uint64_t size;
        uint8_t* output; ///< GPU buffer of tile_width * tile_height * 3 bytes.
    };

    /**
     * @param device_id        HIP device, or a negative number for the current device.
     * @param jpeg_color_space Color space of the tiles as in decode_libjpeg(): 2 (RGB), 3 (YCbCr) or 0 (unknown).
     * @param max_batch_size   Tiles to decode at once at most; it sizes the GPU buffer. decode() splits longer lists.
     */
    RocJpegDecoder(int fd,
                   int device_id,
                   const uint8_t* jpegtable_data,
                   uint32_t jpegtable_size,
                   uint32_t tile_width,
                   uint32_t tile_height,
                   int jpeg_color_space,
                   uint32_t max_batch_size);
    ~RocJpegDecoder();
    RocJpegDecoder(const RocJpegDecoder&) = delete;
    RocJpegDecoder& operator=(const RocJpegDecoder&) = delete;

    /// Switches to another TIFF directory. The arguments are those of the constructor. The HIP stream and the rocJPEG
    /// handle stay, and so does the GPU buffer if it is large enough.
    void reset(int fd,
               const uint8_t* jpegtable_data,
               uint32_t jpegtable_size,
               uint32_t tile_width,
               uint32_t tile_height,
               int jpeg_color_space,
               uint32_t max_batch_size);

    /// Frees the GPU buffer. The next decode() allocates it again.
    void free_buffer();

    /// Returns the size of the GPU buffer in bytes.
    size_t buffer_size() const
    {
        return staging_size_;
    }

    /// Decodes `tiles`. The outputs are ready when the function returns.
    void decode(const std::vector<Tile>& tiles);

    int device_id() const
    {
        return device_id_;
    }

private:
    void release();
    void decode_on_gpu(const std::vector<const Tile*>& tiles, const std::vector<std::vector<uint8_t>>& streams);
    void decode_on_cpu(const Tile& tile, std::vector<uint8_t>& stream);

    int fd_ = -1;
    int device_id_ = 0;
    std::vector<uint8_t> jpegtable_;
    uint32_t tile_width_ = 0;
    uint32_t tile_height_ = 0;
    int jpeg_color_space_ = 0;
    uint32_t tiles_per_submission_ = 1;

    RocJpegHandle handle_ = nullptr; ///< Null if the GPU has no JPEG decoder.
    RocJpegDecodeCaps caps_{};
    hipStream_t stream_ = nullptr;

    // rocJPEG writes whole blocks, so it decodes into padded buffers and not directly into the outputs.
    std::vector<RocJpegStreamHandle> jpeg_streams_;
    uint8_t* staging_ = nullptr;
    size_t staging_size_ = 0;
};

} // namespace cuslide::jpeg
