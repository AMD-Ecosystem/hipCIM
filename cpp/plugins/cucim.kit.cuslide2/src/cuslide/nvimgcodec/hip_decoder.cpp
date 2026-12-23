/*
 * SPDX-License-Identifier: Apache-2.0
 */

// The region decoder for HIP builds. rocJPEG decodes JPEG tiles for GPU output. The CPU codecs of the cuslide plugin
// decode everything else, and the result is copied to the GPU if needed.

#include "nvimgcodec_decoder.h"

#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <format>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>

#include <cucim/memory/memory_manager.h>
#include <cucim/util/checked_math.h>
#include <cucim/util/print.h>

#include "cuslide/jpeg/jpeg_header.h"
#include "cuslide/jpeg/libjpeg_turbo.h"
#include "cuslide/jpeg/librocjpeg.h"
#include "cuslide/jpeg2k/libopenjpeg.h"
#include "cuslide/lzw/lzw.h"
#include "hip_code_stream.h"
#include "libdeflate.h"
#include "nvimgcodec_tiff_parser.h"

namespace cuslide2::nvimgcodec
{

constexpr uint16_t kCompressionNone = 1;
constexpr uint16_t kCompressionLzw = 5;
constexpr uint16_t kCompressionJpeg = 7;
constexpr uint16_t kCompressionAdobeDeflate = 8;
constexpr uint16_t kCompressionDeflate = 32946;
constexpr uint16_t kCompressionAperioYCbCr = 33003;
constexpr uint16_t kCompressionAperioRGB = 33005;
constexpr uint16_t kCompressionJpeg2000 = 34712;

constexpr uint16_t kPhotometricRGB = 2;
constexpr uint16_t kPhotometricYCbCr = 6;

constexpr uint32_t kMaxTilesPerGroup = 128;
constexpr size_t kMaxGroupBytes = size_t{ 128 } << 20;
/// An idle decoder keeps its GPU buffers only if they are not larger than this in total.
constexpr size_t kMaxIdleBytes = size_t{ 16 } << 20;

static void check_hip(hipError_t status, const char* action)
{
    if (status != hipSuccess)
    {
        throw std::runtime_error(std::format("HIP error while {}: {}", action, hipGetErrorString(status)));
    }
}

/// A rocJPEG decoder and the GPU memory for decoded tiles.
struct GpuTileDecoder
{
    std::unique_ptr<cuslide::jpeg::RocJpegDecoder> jpeg;
    uint8_t* tiles = nullptr;
    size_t tiles_size = 0;

    ~GpuTileDecoder()
    {
        free_tiles();
    }

    void free_tiles()
    {
        if (tiles)
        {
            (void)hipFree(tiles);
            tiles = nullptr;
            tiles_size = 0;
        }
    }
};

/// Keeps decoders between reads, for all images, because creating and destroying their HIP streams is slow.
class GpuTileDecoderPool
{
public:
    static GpuTileDecoderPool& instance()
    {
        // Not destroyed, because the HIP runtime may be gone when static objects are.
        static auto* pool = new GpuTileDecoderPool();
        return *pool;
    }

    /// Returns null if no decoder is idle.
    std::unique_ptr<GpuTileDecoder> acquire(int device)
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        std::vector<std::unique_ptr<GpuTileDecoder>>& decoders = idle_[device];
        if (decoders.empty())
        {
            return nullptr;
        }
        std::unique_ptr<GpuTileDecoder> decoder = std::move(decoders.back());
        decoders.pop_back();
        return decoder;
    }

    /// Takes back a decoder that has no work left.
    void release(int device, std::unique_ptr<GpuTileDecoder> decoder)
    {
        if (decoder->tiles_size + decoder->jpeg->buffer_size() > kMaxIdleBytes)
        {
            decoder->free_tiles();
            decoder->jpeg->free_buffer();
        }
        const std::lock_guard<std::mutex> lock(mutex_);
        idle_[device].push_back(std::move(decoder));
    }

private:
    std::mutex mutex_;
    std::map<int, std::vector<std::unique_ptr<GpuTileDecoder>>> idle_; ///< By HIP device.
};

/// A region of the image and the memory it is decoded into.
struct Target
{
    int64_t x;
    int64_t y;
    int64_t width;
    int64_t height;
    uint8_t* data;
};

/// The part of a tile that belongs to a region.
struct Overlap
{
    int64_t tile_x;
    int64_t tile_y;
    int64_t target_x;
    int64_t target_y;
    int64_t width;
    int64_t height;
};

/// A tile and the regions that need it.
struct TileUse
{
    uint32_t index;
    std::vector<const Target*> targets;
};

static uint32_t get_tiles_across(const nvimgcodecCodeStream& stream)
{
    return (stream.width - 1) / stream.tile_width + 1;
}

static uint32_t get_tiles_down(const nvimgcodecCodeStream& stream)
{
    return (stream.height - 1) / stream.tile_height + 1;
}

static size_t get_pixel_size(const nvimgcodecCodeStream& stream)
{
    return static_cast<size_t>(stream.samples_per_pixel) * stream.bytes_per_sample;
}

static bool is_inside_image(const nvimgcodecCodeStream& stream, const Target& target)
{
    return target.x >= 0 && target.y >= 0 && target.x + target.width <= stream.width &&
           target.y + target.height <= stream.height;
}

static Overlap get_overlap(const nvimgcodecCodeStream& stream, uint32_t tile_index, const Target& target)
{
    const int64_t tile_x = static_cast<int64_t>(tile_index % get_tiles_across(stream)) * stream.tile_width;
    const int64_t tile_y = static_cast<int64_t>(tile_index / get_tiles_across(stream)) * stream.tile_height;
    const int64_t x = std::max(tile_x, target.x);
    const int64_t y = std::max(tile_y, target.y);
    const int64_t end_x = std::min({ tile_x + stream.tile_width, target.x + target.width, int64_t{ stream.width } });
    const int64_t end_y = std::min({ tile_y + stream.tile_height, target.y + target.height, int64_t{ stream.height } });
    return { x - tile_x, y - tile_y, x - target.x, y - target.y, end_x - x, end_y - y };
}

/// Lists every tile that a region needs, once.
static std::vector<TileUse> find_tiles(const nvimgcodecCodeStream& stream, const std::vector<Target>& targets)
{
    std::map<uint32_t, std::vector<const Target*>> tiles;
    for (const Target& target : targets)
    {
        const int64_t x = std::max<int64_t>(target.x, 0);
        const int64_t y = std::max<int64_t>(target.y, 0);
        const int64_t end_x = std::min<int64_t>(target.x + target.width, stream.width);
        const int64_t end_y = std::min<int64_t>(target.y + target.height, stream.height);
        if (x >= end_x || y >= end_y)
        {
            continue;
        }
        for (int64_t row = y / stream.tile_height; row <= (end_y - 1) / stream.tile_height; ++row)
        {
            for (int64_t column = x / stream.tile_width; column <= (end_x - 1) / stream.tile_width; ++column)
            {
                tiles[static_cast<uint32_t>(row * get_tiles_across(stream) + column)].push_back(&target);
            }
        }
    }
    std::vector<TileUse> result;
    result.reserve(tiles.size());
    for (auto& [index, users] : tiles)
    {
        result.push_back({ index, std::move(users) });
    }
    return result;
}

static void check_tile_range(const nvimgcodecCodeStream& stream, uint32_t index)
{
    if (index >= stream.offsets.size() || stream.offsets[index] > stream.file_size ||
        stream.byte_counts[index] > stream.file_size - stream.offsets[index])
    {
        throw std::runtime_error(std::format("TIFF tile {} is outside the file", index));
    }
}

static int get_jpeg_color_space(const nvimgcodecCodeStream& stream)
{
    if (stream.is_planar || stream.samples_per_pixel != 3)
    {
        return 0;
    }
    return stream.photometric == kPhotometricRGB ? 2 : stream.photometric == kPhotometricYCbCr ? 3 : 0;
}

static int get_num_threads()
{
    // The default is the one of the nvImageCodec decoder.
    const int hardware_threads = static_cast<int>(std::thread::hardware_concurrency());
    const int default_threads = std::clamp(hardware_threads / 4, 1, 8);
    const char* variable = std::getenv("CUCIM_MAX_DECODER_THREADS");
    if (!variable)
    {
        return default_threads;
    }
    char* end = nullptr;
    const long value = std::strtol(variable, &end, 10);
    if (end == variable || *end != '\0' || value < 0)
    {
        return default_threads;
    }
    return value == 0 ? std::max(hardware_threads, 1) : static_cast<int>(std::min(value, 1024L));
}

/// Calls function(i) for each i below `count` on several threads. Rethrows the first exception.
template <typename Function>
static void parallel_for(size_t count, const Function& function)
{
    std::atomic<size_t> next{ 0 };
    std::exception_ptr error;
    std::mutex error_mutex;
    auto work = [&]() {
        try
        {
            for (size_t i = next++; i < count; i = next++)
            {
                function(i);
            }
        }
        catch (...)
        {
            next = count;
            const std::lock_guard<std::mutex> lock(error_mutex);
            if (!error)
            {
                error = std::current_exception();
            }
        }
    };
    {
        std::vector<std::jthread> threads;
        const size_t num_threads = std::min<size_t>(count, get_num_threads());
        for (size_t i = 1; i < num_threads; ++i)
        {
            threads.emplace_back(work);
        }
        work();
    }
    if (error)
    {
        std::rethrow_exception(error);
    }
}

/// Undoes byte order and horizontal differencing.
template <typename T>
static void restore_samples(
    uint8_t* data, size_t width, size_t height, size_t channels, bool swap_bytes, bool differenced)
{
    for (size_t row = 0; row < height; ++row)
    {
        T* samples = reinterpret_cast<T*>(data) + row * width * channels;
        if constexpr (sizeof(T) == 2)
        {
            if (swap_bytes)
            {
                std::transform(samples, samples + width * channels, samples,
                               [](T value) { return __builtin_bswap16(value); });
            }
        }
        if (differenced)
        {
            for (size_t i = channels; i < width * channels; ++i)
            {
                samples[i] += samples[i - channels];
            }
        }
    }
}

static void decode_jpeg_tile(const nvimgcodecCodeStream& stream,
                             uint32_t index,
                             const std::vector<uint8_t>& data,
                             uint32_t rows,
                             size_t channels,
                             std::vector<uint8_t>& raster)
{
    std::vector<uint8_t> jpeg = cuslide::jpeg::splice_jpeg_tables(
        stream.jpeg_tables.data(), stream.jpeg_tables.size(), data.data(), data.size());
    const cuslide::jpeg::JpegHeader header = cuslide::jpeg::parse_jpeg_header(jpeg.data(), jpeg.size());
    // The last strip may be shorter than the others.
    if (!header.valid || header.width != stream.tile_width || header.height < rows ||
        header.height > stream.tile_height || header.num_components != static_cast<int>(channels))
    {
        throw std::runtime_error(std::format("JPEG tile {} is corrupt", index));
    }

    // decode_libjpeg() writes RGB, also for grayscale tiles
    const size_t num_pixels = static_cast<size_t>(stream.tile_width) * stream.tile_height;
    std::vector<uint8_t> rgb;
    if (channels == 1)
    {
        rgb.resize(num_pixels * 3);
    }
    uint8_t* output = channels == 1 ? rgb.data() : raster.data();
    if (!cuslide::jpeg::decode_libjpeg(-1, jpeg.data(), 0, jpeg.size(), nullptr, 0, &output,
                                       cucim::io::Device("cpu"), get_jpeg_color_space(stream)))
    {
        throw std::runtime_error(std::format("Failed to decode JPEG tile {}", index));
    }
    for (size_t i = 0; i < rgb.size() / 3; ++i)
    {
        raster[i] = rgb[i * 3];
    }
}

/// Checks what decode_libopenjpeg() takes for granted: a codestream with the size of the tile, 8-bit samples and, if
/// they are not converted from YCbCr, components of equal size.
static bool is_jpeg2000_valid(
    const std::vector<uint8_t>& data, uint32_t width, uint32_t min_height, uint32_t max_height, bool is_ycbcr)
{
    // The size segment always comes first: two markers, length, capabilities, then the end and the start of the image.
    // The number of components is at 40, and each has a precision and the distances between its samples in x and y.
    if (data.size() < 51 || data[0] != 0xFF || data[1] != 0x4F || data[2] != 0xFF || data[3] != 0x51)
    {
        return false;
    }
    auto read = [&data](size_t position) {
        return static_cast<uint32_t>(data[position]) << 24 | data[position + 1] << 16 | data[position + 2] << 8 |
               data[position + 3];
    };
    const uint32_t height = read(12) - read(20);
    if (read(8) - read(16) != width || height < min_height || height > max_height || data[40] != 0 || data[41] != 3)
    {
        return false;
    }
    for (size_t position = 42; position < 51; position += 3)
    {
        constexpr uint8_t kUnsigned8Bit = 7;
        const bool is_subsampled = data[position + 1] != 1 || data[position + 2] != 1;
        if (data[position] != kUnsigned8Bit || (is_subsampled && !is_ycbcr))
        {
            return false;
        }
    }
    return true;
}

/// Tells whether a JPEG 2000 codestream uses the multiple component transform. Its components are RGB then.
static bool has_component_transform(const std::vector<uint8_t>& data)
{
    constexpr uint8_t kCodingStyleDefault = 0x52;
    constexpr uint8_t kStartOfTilePart = 0x90;
    // The main header is a list of segments, each with a marker and a length, after the two bytes of the first marker.
    size_t position = 2;
    while (position + 4 <= data.size() && data[position] == 0xFF && data[position + 1] != kStartOfTilePart)
    {
        if (data[position + 1] == kCodingStyleDefault)
        {
            return position + 8 < data.size() && data[position + 8] == 1;
        }
        position += 2 + (data[position + 2] << 8 | data[position + 3]);
    }
    return false;
}

/// Decodes a Deflate tile. Fails below `min_size` bytes, which decode_deflate() of cuslide does not check.
static bool decode_deflate_tile(const std::vector<uint8_t>& data, size_t min_size, std::vector<uint8_t>& raster)
{
    const std::unique_ptr<libdeflate_decompressor, decltype(&libdeflate_free_decompressor)> decompressor(
        libdeflate_alloc_decompressor(), &libdeflate_free_decompressor);
    size_t size = 0;
    return decompressor &&
           libdeflate_zlib_decompress(decompressor.get(), data.data(), data.size(), raster.data(), raster.size(),
                                      &size) == LIBDEFLATE_SUCCESS &&
           size >= min_size;
}

/// Decodes a tile, or one channel of it if the channels are stored separately, into `raster`.
static void decode_tile_on_cpu(const nvimgcodecCodeStream& stream, uint32_t index, std::vector<uint8_t>& raster)
{
    const size_t channels = stream.is_planar ? 1 : stream.samples_per_pixel;
    const uint32_t row = index / get_tiles_across(stream) % get_tiles_down(stream);
    // Rows in the file; the last strip has only those of the image.
    const uint32_t rows =
        stream.is_tiled ? stream.tile_height : std::min(stream.tile_height, stream.height - row * stream.tile_height);
    const size_t row_size = stream.tile_width * channels * stream.bytes_per_sample;
    const size_t stored_size = rows * row_size;

    check_tile_range(stream, index);
    // The sizes come from the file, so they can be anything. A valid strip can be as large as the image.
    const size_t sample_size = channels * stream.bytes_per_sample;
    raster.assign(stream.is_tiled ?
                      cucim::util::checked_tile_size(stream.tile_width, stream.tile_height, sample_size) :
                      cucim::util::checked_raster_size(stream.tile_width, stream.tile_height, sample_size),
                  stream.background);
    if (stream.byte_counts[index] == 0)
    {
        return;
    }

    std::vector<uint8_t> data(stream.byte_counts[index]);
    size_t done = 0;
    while (done < data.size())
    {
        const ssize_t count = pread(stream.fd, data.data() + done, data.size() - done, stream.offsets[index] + done);
        if (count <= 0)
        {
            throw std::runtime_error(std::format("Failed to read TIFF tile {}", index));
        }
        done += count;
    }

    const cucim::io::Device cpu("cpu");
    uint8_t* output = raster.data();
    bool is_decoded = true;
    switch (stream.compression)
    {
    case kCompressionJpeg:
        decode_jpeg_tile(stream, index, data, rows, channels, raster);
        return;
    case kCompressionAperioYCbCr:
    case kCompressionAperioRGB:
    case kCompressionJpeg2000: {
        const bool is_marked_ycbcr =
            stream.compression == kCompressionAperioYCbCr ||
            (stream.compression == kCompressionJpeg2000 && stream.photometric == kPhotometricYCbCr);
        const bool is_ycbcr = is_marked_ycbcr && !has_component_transform(data);
        if (!is_jpeg2000_valid(data, stream.tile_width, rows, stream.tile_height, is_ycbcr))
        {
            throw std::runtime_error(std::format("JPEG 2000 tile {} is corrupt", index));
        }
        cuslide::jpeg2k::decode_libopenjpeg(
            -1, data.data(), 0, data.size(), &output, raster.size(), cpu,
            is_ycbcr ? cuslide::jpeg2k::ColorSpace::kSYCC : cuslide::jpeg2k::ColorSpace::kRGB);
        return;
    }
    case kCompressionLzw: {
        // decode_lzw() does not stop at the end of the data. A code of only ones has no string, except as the last
        // entry of a full table, so these bytes end the decoding with an error if the tile is not complete.
        const size_t size = data.size();
        data.resize(size + 8, 0xFF);
        is_decoded = cuslide::lzw::decode_lzw(-1, data.data(), 0, size, &output, stored_size, cpu);
        break;
    }
    case kCompressionAdobeDeflate:
    case kCompressionDeflate:
        // Some writers fill up the last strip, so allow the full size.
        is_decoded = decode_deflate_tile(data, stored_size, raster);
        break;
    case kCompressionNone:
        is_decoded = data.size() >= stored_size;
        if (is_decoded)
        {
            std::memcpy(output, data.data(), stored_size);
        }
        break;
    default:
        is_decoded = false;
        break;
    }
    if (!is_decoded)
    {
        throw std::runtime_error(std::format("Failed to decode TIFF tile {}", index));
    }

    const bool is_differenced = stream.compression != kCompressionNone && stream.predictor == 2;
    if (stream.bytes_per_sample == 1)
    {
        restore_samples<uint8_t>(output, stream.tile_width, rows, channels, false, is_differenced);
    }
    else
    {
        restore_samples<uint16_t>(output, stream.tile_width, rows, channels, stream.swap_bytes, is_differenced);
    }
}

/// Decodes regions into host memory.
static void decode_on_cpu(const nvimgcodecCodeStream& stream, const std::vector<Target>& targets)
{
    const size_t pixel_size = get_pixel_size(stream);
    for (const Target& target : targets)
    {
        if (!is_inside_image(stream, target))
        {
            std::memset(target.data, 0, target.width * target.height * pixel_size);
        }
    }

    const std::vector<TileUse> tiles = find_tiles(stream, targets);
    const uint32_t planes = stream.is_planar ? stream.samples_per_pixel : 1;
    const uint32_t tiles_per_plane = get_tiles_across(stream) * get_tiles_down(stream);
    parallel_for(tiles.size() * planes, [&](size_t i) {
        const TileUse& tile = tiles[i / planes];
        const uint32_t plane = i % planes;
        std::vector<uint8_t> raster;
        decode_tile_on_cpu(stream, plane * tiles_per_plane + tile.index, raster);

        const size_t sample_size = stream.bytes_per_sample;
        const size_t tile_pixel_size = pixel_size / planes;
        for (const Target* target : tile.targets)
        {
            const Overlap overlap = get_overlap(stream, tile.index, *target);
            for (int64_t row = 0; row < overlap.height; ++row)
            {
                const uint8_t* source =
                    raster.data() +
                    ((overlap.tile_y + row) * stream.tile_width + overlap.tile_x) * tile_pixel_size;
                uint8_t* output =
                    target->data + ((overlap.target_y + row) * target->width + overlap.target_x) * pixel_size;
                if (planes == 1)
                {
                    std::memcpy(output, source, overlap.width * pixel_size);
                    continue;
                }
                for (int64_t column = 0; column < overlap.width; ++column)
                {
                    std::memcpy(output + column * pixel_size + plane * sample_size, source + column * sample_size,
                                sample_size);
                }
            }
        }
    });
}

/// Returns why the tiles are decoded on the CPU for GPU output, or an empty string if rocJPEG can decode them.
static std::string get_cpu_reason(const nvimgcodecCodeStream& stream)
{
    switch (stream.compression)
    {
    case kCompressionJpeg:
        if (!stream.is_tiled)
        {
            return "JPEG strips";
        }
        if (stream.is_planar || stream.samples_per_pixel != 3)
        {
            return "JPEG tiles without three interleaved channels";
        }
        return {};
    case kCompressionAperioYCbCr:
    case kCompressionAperioRGB:
    case kCompressionJpeg2000:
        return "JPEG 2000 tiles";
    case kCompressionLzw:
        return "LZW tiles";
    case kCompressionNone:
        return "Uncompressed tiles";
    default:
        return "Deflate tiles";
    }
}

static void warn_cpu_decoding(const std::string& reason)
{
    static std::mutex mutex;
    static std::set<std::string> reported;
    const std::lock_guard<std::mutex> lock(mutex);
    if (reported.insert(reason).second)
    {
        cucim::print(stderr, "[Warning] {} are decoded on the CPU and copied to the GPU.\n", reason);
    }
}

/// Decodes regions of a tiled JPEG image into GPU memory. Returns when the pixels are there.
static void decode_on_gpu(nvimgcodecCodeStream& stream, const std::vector<Target>& targets, hipStream_t copy_stream)
{
    constexpr size_t kPixelSize = 3;
    for (const Target& target : targets)
    {
        if (!is_inside_image(stream, target))
        {
            check_hip(hipMemsetAsync(target.data, 0, target.width * target.height * kPixelSize, copy_stream),
                      "clearing a region");
        }
    }

    std::vector<TileUse> tiles = find_tiles(stream, targets);
    std::erase_if(tiles, [&](const TileUse& tile) {
        check_tile_range(stream, tile.index);
        if (stream.byte_counts[tile.index] != 0)
        {
            return false;
        }
        for (const Target* target : tile.targets)
        {
            const Overlap overlap = get_overlap(stream, tile.index, *target);
            check_hip(hipMemset2DAsync(
                          target->data + (overlap.target_y * target->width + overlap.target_x) * kPixelSize,
                          target->width * kPixelSize, stream.background, overlap.width * kPixelSize, overlap.height,
                          copy_stream),
                      "filling an empty tile");
        }
        return true;
    });

    if (!tiles.empty())
    {
        const size_t tile_size = cucim::util::checked_tile_size(stream.tile_width, stream.tile_height, kPixelSize);
        const uint32_t group_size = std::min<size_t>(
            tiles.size(), std::clamp<size_t>(kMaxGroupBytes / tile_size, 1, kMaxTilesPerGroup));

        int device = 0;
        check_hip(hipGetDevice(&device), "getting the current device");
        const std::lock_guard<std::mutex> lock(stream.gpu_mutex);
        std::unique_ptr<GpuTileDecoder> decoder = GpuTileDecoderPool::instance().acquire(device);
        try
        {
            if (decoder)
            {
                decoder->jpeg->reset(stream.fd, stream.jpeg_tables.data(), stream.jpeg_tables.size(),
                                     stream.tile_width, stream.tile_height, get_jpeg_color_space(stream), group_size);
            }
            else
            {
                decoder = std::make_unique<GpuTileDecoder>();
                decoder->jpeg = std::make_unique<cuslide::jpeg::RocJpegDecoder>(
                    stream.fd, device, stream.jpeg_tables.data(), stream.jpeg_tables.size(), stream.tile_width,
                    stream.tile_height, get_jpeg_color_space(stream), group_size);
            }
            if (decoder->tiles_size < group_size * tile_size)
            {
                decoder->free_tiles();
                check_hip(hipMalloc(reinterpret_cast<void**>(&decoder->tiles), group_size * tile_size),
                          "allocating memory for decoded tiles");
                decoder->tiles_size = group_size * tile_size;
            }

            for (size_t start = 0; start < tiles.size(); start += group_size)
            {
                const size_t count = std::min<size_t>(group_size, tiles.size() - start);
                std::vector<cuslide::jpeg::RocJpegDecoder::Tile> jpeg_tiles;
                for (size_t i = 0; i < count; ++i)
                {
                    const uint32_t index = tiles[start + i].index;
                    jpeg_tiles.push_back({ index, stream.offsets[index], stream.byte_counts[index],
                                           decoder->tiles + i * tile_size });
                }
                decoder->jpeg->decode(jpeg_tiles);

                for (size_t i = 0; i < count; ++i)
                {
                    const TileUse& tile = tiles[start + i];
                    for (const Target* target : tile.targets)
                    {
                        const Overlap overlap = get_overlap(stream, tile.index, *target);
                        check_hip(
                            hipMemcpy2DAsync(
                                target->data + (overlap.target_y * target->width + overlap.target_x) * kPixelSize,
                                target->width * kPixelSize,
                                jpeg_tiles[i].output +
                                    (overlap.tile_y * stream.tile_width + overlap.tile_x) * kPixelSize,
                                stream.tile_width * kPixelSize, overlap.width * kPixelSize, overlap.height,
                                hipMemcpyDeviceToDevice, copy_stream),
                            "copying a tile");
                    }
                }
                // The next group and the next caller write to the same memory.
                check_hip(hipStreamSynchronize(copy_stream), "waiting for copied tiles");
            }
            GpuTileDecoderPool::instance().release(device, std::move(decoder));
        }
        catch (...)
        {
            // Do not keep a decoder that failed.
            (void)hipStreamSynchronize(copy_stream);
            decoder.reset();
            throw;
        }
    }
    check_hip(hipStreamSynchronize(copy_stream), "waiting for a region");
}

static void decode_regions(nvimgcodecCodeStream& stream,
                           const std::vector<Target>& targets,
                           bool use_device_memory,
                           hipStream_t copy_stream)
{
    if (!use_device_memory)
    {
        decode_on_cpu(stream, targets);
        return;
    }
    const std::string reason = get_cpu_reason(stream);
    if (reason.empty())
    {
        decode_on_gpu(stream, targets, copy_stream);
        return;
    }

    warn_cpu_decoding(reason);
    std::vector<std::vector<uint8_t>> rasters;
    std::vector<Target> host_targets = targets;
    for (Target& target : host_targets)
    {
        target.data = rasters.emplace_back(target.width * target.height * get_pixel_size(stream)).data();
    }
    decode_on_cpu(stream, host_targets);
    for (size_t i = 0; i < targets.size(); ++i)
    {
        check_hip(hipMemcpy(targets[i].data, rasters[i].data(), rasters[i].size(), hipMemcpyHostToDevice),
                  "copying a region to the GPU");
    }
}

static nvimgcodecCodeStream& get_code_stream(const IfdInfo& ifd_info)
{
    if (!ifd_info.sub_code_stream)
    {
        throw std::runtime_error(std::format("IFD[{}] has no image", ifd_info.index));
    }
    nvimgcodecCodeStream& stream = *ifd_info.sub_code_stream;
    if (!stream.unsupported.empty())
    {
        throw std::runtime_error(
            std::format("cuslide2 cannot decode IFD[{}] on AMD GPUs or on the CPU: {} is not supported", ifd_info.index,
                        stream.unsupported));
    }
    return stream;
}

static bool is_device_memory(const void* buffer)
{
    cudaPointerAttributes attributes{};
    return cudaPointerGetAttributes(&attributes, buffer) == cudaSuccess &&
           (attributes.type == cudaMemoryTypeDevice || attributes.type == cudaMemoryTypeManaged);
}

static void free_buffer(uint8_t* buffer, bool is_on_device)
{
    if (is_on_device)
    {
        (void)hipFree(buffer);
    }
    else
    {
        cucim_free(buffer);
    }
}

struct BatchDecodeStateImpl
{
    std::future<void> future;
    std::vector<BatchDecodeResult> results;
    bool owns_buffers = false;
    bool use_device_memory = false;

    ~BatchDecodeStateImpl()
    {
        if (future.valid())
        {
            future.wait();
        }
        if (owns_buffers)
        {
            for (const BatchDecodeResult& result : results)
            {
                if (result.buffer)
                {
                    free_buffer(result.buffer, use_device_memory);
                }
            }
        }
    }
};

BatchDecodeState::BatchDecodeState() : impl(new BatchDecodeStateImpl())
{
}

BatchDecodeState::~BatchDecodeState()
{
    delete impl;
}

BatchDecodeState::BatchDecodeState(BatchDecodeState&& other) noexcept : impl(std::exchange(other.impl, nullptr))
{
}

BatchDecodeState& BatchDecodeState::operator=(BatchDecodeState&& other) noexcept
{
    std::swap(impl, other.impl);
    return *this;
}

bool BatchDecodeState::is_valid() const
{
    return impl && impl->future.valid();
}

/// Allocates what the caller did not provide and lists the work.
static std::vector<Target> prepare_targets(const nvimgcodecCodeStream& stream,
                                           const std::vector<RoiRegion>& regions,
                                           const cucim::io::Device& out_device,
                                           const std::vector<uint8_t*>& output_buffers,
                                           BatchDecodeStateImpl& state)
{
    if (!output_buffers.empty() && output_buffers.size() != regions.size())
    {
        throw std::runtime_error("The number of output buffers differs from the number of regions");
    }
    state.owns_buffers = output_buffers.empty();
    state.use_device_memory = out_device.type() == cucim::io::DeviceType::kCUDA &&
                              (state.owns_buffers || is_device_memory(output_buffers.front()));

    std::vector<Target> targets;
    for (size_t i = 0; i < regions.size(); ++i)
    {
        const RoiRegion& region = regions[i];
        const size_t size = cucim::util::checked_mul3(region.width, region.height, get_pixel_size(stream));
        uint8_t* buffer = nullptr;
        if (!state.owns_buffers)
        {
            buffer = output_buffers[i];
        }
        else if (state.use_device_memory)
        {
            check_hip(hipMalloc(reinterpret_cast<void**>(&buffer), size), "allocating memory for a region");
        }
        else
        {
            buffer = static_cast<uint8_t*>(cucim_malloc(size));
        }
        if (!buffer)
        {
            throw std::runtime_error("Failed to allocate memory for a region");
        }
        state.results.push_back({ buffer, size, false });
        // Callers convert coordinates left of or above the image to unsigned.
        targets.push_back({ static_cast<int32_t>(region.x), static_cast<int32_t>(region.y), region.width, region.height,
                            buffer });
    }
    return targets;
}

bool decode_ifd_region_nvimgcodec(const IfdInfo& ifd_info,
                                  nvimgcodecCodeStream_t /*main_code_stream*/,
                                  uint32_t x,
                                  uint32_t y,
                                  uint32_t width,
                                  uint32_t height,
                                  uint8_t*& output_buffer,
                                  const cucim::io::Device& out_device,
                                  cudaStream_t cuda_stream)
{
    nvimgcodecCodeStream& stream = get_code_stream(ifd_info);
    std::vector<uint8_t*> output_buffers;
    if (output_buffer)
    {
        output_buffers.push_back(output_buffer);
    }
    BatchDecodeStateImpl state;
    const std::vector<Target> targets =
        prepare_targets(stream, { { x, y, width, height } }, out_device, output_buffers, state);
    decode_regions(stream, targets, state.use_device_memory, cuda_stream);
    output_buffer = state.results[0].buffer;
    state.owns_buffers = false;
    return true;
}

BatchDecodeState schedule_batch_decode(const IfdInfo& ifd_info,
                                       nvimgcodecCodeStream_t /*main_code_stream*/,
                                       const std::vector<RoiRegion>& regions,
                                       const cucim::io::Device& out_device,
                                       cudaStream_t cuda_stream,
                                       const std::vector<uint8_t*>& output_buffers)
{
    BatchDecodeState state;
    if (regions.empty())
    {
        return state;
    }
    nvimgcodecCodeStream& stream = get_code_stream(ifd_info);
    std::vector<Target> targets = prepare_targets(stream, regions, out_device, output_buffers, *state.impl);

    const bool use_device_memory = state.impl->use_device_memory;
    int device = 0;
    if (use_device_memory)
    {
        check_hip(hipGetDevice(&device), "getting the current device");
    }
    auto decode = [&stream, targets = std::move(targets), use_device_memory, device, cuda_stream]() {
        if (use_device_memory)
        {
            // Each thread has its own current device.
            check_hip(hipSetDevice(device), "setting the device");
        }
        decode_regions(stream, targets, use_device_memory, cuda_stream);
    };
    state.impl->future = std::async(std::launch::async, std::move(decode));
    return state;
}

std::vector<BatchDecodeResult> wait_batch_decode(BatchDecodeState& state)
{
    if (!state.is_valid())
    {
        return {};
    }
    state.impl->future.get();
    for (BatchDecodeResult& result : state.impl->results)
    {
        result.success = true;
    }
    // The caller frees the buffers now.
    return std::exchange(state.impl->results, {});
}

std::vector<BatchDecodeResult> decode_batch_regions_nvimgcodec(const IfdInfo& ifd_info,
                                                               nvimgcodecCodeStream_t main_code_stream,
                                                               const std::vector<RoiRegion>& regions,
                                                               const cucim::io::Device& out_device,
                                                               cudaStream_t cuda_stream)
{
    BatchDecodeState state = schedule_batch_decode(ifd_info, main_code_stream, regions, out_device, cuda_stream);
    return wait_batch_decode(state);
}

} // namespace cuslide2::nvimgcodec

nvimgcodecCodeStream::nvimgcodecCodeStream() = default;

nvimgcodecCodeStream::~nvimgcodecCodeStream()
{
    if (owns_fd && fd >= 0)
    {
        close(fd);
    }
}
