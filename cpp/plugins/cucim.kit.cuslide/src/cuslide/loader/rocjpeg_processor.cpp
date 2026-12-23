/*
 * SPDX-License-Identifier: Apache-2.0
 */

#include "rocjpeg_processor.h"

#include <algorithm>
#include <bit>
#include <unordered_set>
#include <vector>

#include <cucim/cache/image_cache_manager.h>

namespace cuslide::loader
{

constexpr uint32_t kMaxGpuBatchSize = 1024;

RocJpegProcessor::RocJpegProcessor(CuCIMFileHandle* file_handle,
                                   const cuslide::tiff::IFD* ifd,
                                   const cucim::io::Device& device,
                                   const uint32_t batch_size,
                                   const uint32_t maximum_tile_count,
                                   const uint8_t* jpegtable_data,
                                   const uint32_t jpegtable_size,
                                   const int jpeg_color_space)
    : cucim::loader::BatchDataProcessor(batch_size),
      gpu_batch_size_(std::bit_ceil(std::clamp(maximum_tile_count, 1u, kMaxGpuBatchSize))),
      tile_raster_nbytes_(ifd->tile_raster_size_nbytes()),
      decoder_(file_handle->fd,
               device.index(),
               jpegtable_data,
               jpegtable_size,
               ifd->tile_width(),
               ifd->tile_height(),
               jpeg_color_space,
               gpu_batch_size_)
{
    cucim::cache::ImageCacheConfig cache_config{};
    cache_config.type = cucim::cache::CacheType::kPerProcess;
    cache_config.memory_capacity = 1024 * 1024; // in MiB; the number of items is the limit that applies
    cache_config.capacity = gpu_batch_size_ * 2;
    image_cache_ = cucim::cache::ImageCacheManager::create_cache(cache_config, cucim::io::DeviceType::kCUDA);
}

uint32_t RocJpegProcessor::request(std::deque<uint32_t>& batch_item_counts, const uint32_t num_remaining_patches)
{
    (void)batch_item_counts;
    if (error_)
    {
        std::rethrow_exception(error_);
    }
    if (tiles_.empty())
    {
        return 0;
    }

    // The loader waits for at most gpu_batch_size_ tasks before it calls this function again, and it requests more
    // patches only after such waits. If one of these tasks needs a tile that was not decoded, decode it now.
    const size_t num_next_tasks = std::min<size_t>(tiles_.size(), gpu_batch_size_);
    const bool is_urgent = std::any_of(tiles_.begin(), tiles_.begin() + num_next_tasks, [this](const auto& tile) {
        return tile.size != 0 && !cache_tile_map_.contains(tile.index);
    });

    // Return if the tiles of the previous batch are still in use.
    const auto& first_tile = tiles_.front();
    if (!is_urgent &&
        (first_tile.location_index < fetch_after_.location_index ||
         (first_tile.location_index == fetch_after_.location_index && first_tile.index < fetch_after_.index)))
    {
        return 0;
    }

    // Keep the last batch, because the patches in progress may still use its tiles.
    const size_t num_expired =
        cache_tile_queue_.size() > gpu_batch_size_ ? cache_tile_queue_.size() - gpu_batch_size_ : 0;
    std::unordered_set<uint32_t> available(cache_tile_queue_.begin() + num_expired, cache_tile_queue_.end());
    std::vector<cucim::loader::TileInfo> tiles_to_decode;
    for (const auto& tile : tiles_)
    {
        if (tiles_to_decode.size() >= gpu_batch_size_)
        {
            break;
        }
        if (tile.size != 0 && available.insert(tile.index).second)
        {
            tiles_to_decode.push_back(tile);
        }
    }

    if (tiles_to_decode.size() < gpu_batch_size_ && num_remaining_patches > 0 && !is_urgent)
    {
        return 0; // Wait until more patches are requested.
    }
    if (tiles_to_decode.size() < gpu_batch_size_ && num_remaining_patches == 0)
    {
        fetch_after_ = tiles_.back();
    }
    else if (!cache_tile_queue_.empty())
    {
        fetch_after_ = cache_tile_map_[cache_tile_queue_.back()];
    }

    for (size_t i = 0; i < num_expired; ++i)
    {
        cache_tile_map_.erase(cache_tile_queue_.front());
        cache_tile_queue_.pop_front();
    }
    for (const auto& tile : tiles_to_decode)
    {
        cache_tile_queue_.push_back(tile.index);
        cache_tile_map_.emplace(tile.index, tile);
    }

    try
    {
        decode(tiles_to_decode);
    }
    catch (...)
    {
        // Release the workers that wait for these tiles, or the loader could not be destroyed.
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            error_ = std::current_exception();
        }
        tiles_ready_.notify_all();
        throw;
    }
    return tiles_to_decode.size();
}

void RocJpegProcessor::decode(const std::vector<cucim::loader::TileInfo>& tiles)
{
    if (tiles.empty())
    {
        return;
    }
    const cuslide::jpeg::ScopedHipDevice device(decoder_.device_id());

    std::vector<std::shared_ptr<cucim::cache::ImageCacheValue>> values;
    std::vector<cuslide::jpeg::RocJpegDecoder::Tile> decoder_tiles;
    values.reserve(tiles.size());
    decoder_tiles.reserve(tiles.size());
    for (const auto& tile : tiles)
    {
        auto* data = static_cast<uint8_t*>(image_cache_->allocate(tile_raster_nbytes_));
        if (!data)
        {
            throw std::runtime_error("Failed to allocate GPU memory for a decoded tile");
        }
        values.push_back(image_cache_->create_value(data, tile_raster_nbytes_, cucim::io::DeviceType::kCUDA));
        decoder_tiles.push_back({ static_cast<uint32_t>(tile.index), tile.offset, tile.size, data });
    }
    decoder_.decode(decoder_tiles);

    {
        const std::lock_guard<std::mutex> lock(mutex_);
        while (image_cache_->size() > gpu_batch_size_)
        {
            image_cache_->remove_front();
        }
        for (size_t i = 0; i < tiles.size(); ++i)
        {
            auto key = image_cache_->create_key(0, tiles[i].index);
            image_cache_->insert(key, values[i]);
        }
    }
    tiles_ready_.notify_all();
}

uint32_t RocJpegProcessor::wait_batch(const uint32_t index_in_task,
                                      std::deque<uint32_t>& batch_item_counts,
                                      const uint32_t num_remaining_patches)
{
    // Each task (one patch) consists of several tiles; ask for the next GPU batch when one is consumed.
    if (index_in_task % gpu_batch_size_ == 0)
    {
        request(batch_item_counts, num_remaining_patches);
    }
    return 0;
}

std::shared_ptr<cucim::cache::ImageCacheValue> RocJpegProcessor::wait_for_processing(const uint32_t index)
{
    std::shared_ptr<cucim::cache::ImageCacheValue> value;
    std::unique_lock<std::mutex> lock(mutex_);
    tiles_ready_.wait(lock, [&] {
        if (stopped_ || error_)
        {
            return true;
        }
        auto key = image_cache_->create_key(0, index);
        value = image_cache_->find(key);
        return static_cast<bool>(value);
    });
    return value;
}

void RocJpegProcessor::shutdown()
{
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        stopped_ = true;
    }
    tiles_ready_.notify_all();
}

uint32_t RocJpegProcessor::preferred_loader_prefetch_factor() const
{
    // Enough patches for two GPU batches
    return ((gpu_batch_size_ - 1) / batch_size_ + 1) * 2;
}

} // namespace cuslide::loader
