/*
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <condition_variable>
#include <deque>
#include <exception>
#include <memory>
#include <mutex>
#include <unordered_map>

#include <cucim/filesystem/file_handle.h>
#include <cucim/io/device.h>
#include <cucim/loader/batch_data_processor.h>
#include <cucim/loader/tile_info.h>

#include "cuslide/jpeg/librocjpeg.h"
#include "cuslide/tiff/ifd.h"

namespace cuslide::loader
{

/// Decodes the JPEG tiles of a batched read with rocJPEG; the counterpart of NvJpegProcessor.
class RocJpegProcessor : public cucim::loader::BatchDataProcessor
{
public:
    RocJpegProcessor(CuCIMFileHandle* file_handle,
                     const cuslide::tiff::IFD* ifd,
                     const cucim::io::Device& device,
                     uint32_t batch_size,
                     uint32_t maximum_tile_count,
                     const uint8_t* jpegtable_data,
                     uint32_t jpegtable_size,
                     int jpeg_color_space);

    uint32_t request(std::deque<uint32_t>& batch_item_counts, uint32_t num_remaining_patches) override;
    uint32_t wait_batch(uint32_t index_in_task,
                        std::deque<uint32_t>& batch_item_counts,
                        uint32_t num_remaining_patches) override;

    std::shared_ptr<cucim::cache::ImageCacheValue> wait_for_processing(uint32_t index) override;

    void shutdown() override;

    uint32_t preferred_loader_prefetch_factor() const;

private:
    void decode(const std::vector<cucim::loader::TileInfo>& tiles);

    uint32_t gpu_batch_size_ = 1;
    size_t tile_raster_nbytes_ = 0;
    cuslide::jpeg::RocJpegDecoder decoder_;

    // Tiles that were requested, oldest first; used by the requesting thread only.
    cucim::loader::TileInfo fetch_after_{ -1, -1, 0, 0 };
    std::deque<uint32_t> cache_tile_queue_;
    std::unordered_map<uint32_t, cucim::loader::TileInfo> cache_tile_map_;

    // Shared with the worker threads
    std::mutex mutex_;
    std::condition_variable tiles_ready_;
    std::unique_ptr<cucim::cache::ImageCache> image_cache_;
    bool stopped_ = false;
    std::exception_ptr error_;
};

} // namespace cuslide::loader
