/*
 * SPDX-License-Identifier: Apache-2.0
 */

#include "librocjpeg.h"

#include <drm/amdgpu_drm.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <algorithm>
#include <filesystem>
#include <format>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <unordered_map>

#include <cucim/io/device.h>
#include <cucim/util/print.h>

#include "interleave.h"
#include "jpeg_header.h"
#include "libjpeg_turbo.h"

namespace cuslide::jpeg
{

constexpr int kColorSpaceRGB = 2; // JCS_RGB of libjpeg
constexpr uint32_t kNumComponents = 3;
constexpr uint32_t kMaxTilesPerSubmission = 128;

static void check_hip(hipError_t status, const char* action)
{
    if (status != hipSuccess)
    {
        throw std::runtime_error(std::format("HIP error while {}: {}", action, hipGetErrorString(status)));
    }
}

static void check_rocjpeg(RocJpegStatus status, const std::string& action)
{
    if (status != ROCJPEG_STATUS_SUCCESS)
    {
        throw std::runtime_error(std::format("rocJPEG error while {}: {}", action, rocJpegGetErrorName(status)));
    }
}

static uint32_t align_up(uint32_t value, uint32_t alignment)
{
    return (value + alignment - 1) / alignment * alignment;
}

static void warn_cpu_decoding(const std::string& reason)
{
    static std::mutex mutex;
    static std::set<std::string> reported;
    const std::lock_guard<std::mutex> lock(mutex);
    if (reported.insert(reason).second)
    {
        cucim::print(stderr, "[Warning] JPEG tiles are decoded on the CPU with libjpeg-turbo: {}.\n", reason);
    }
}

/// Returns true if the kernel driver reports that the GPU has no JPEG decoder, and false if it has one or if the driver
/// cannot be asked.
static bool lacks_jpeg_decoder(int device_id)
{
    char pci_bus_id[32]{};
    if (hipDeviceGetPCIBusId(pci_bus_id, sizeof(pci_bus_id), device_id) != hipSuccess)
    {
        return false;
    }
    std::error_code error;
    for (const auto& entry :
         std::filesystem::directory_iterator(std::format("/sys/bus/pci/devices/{}/drm", pci_bus_id), error))
    {
        const std::string name = entry.path().filename();
        if (!name.starts_with("renderD"))
        {
            continue;
        }
        const int fd = open(("/dev/dri/" + name).c_str(), O_RDWR | O_CLOEXEC);
        if (fd < 0)
        {
            return false;
        }
        drm_amdgpu_info_hw_ip decoder{};
        drm_amdgpu_info request{};
        request.return_pointer = reinterpret_cast<uintptr_t>(&decoder);
        request.return_size = sizeof(decoder);
        request.query = AMDGPU_INFO_HW_IP_INFO;
        request.query_hw_ip.type = AMDGPU_HW_IP_VCN_JPEG;
        const int status = ioctl(fd, DRM_IOCTL_AMDGPU_INFO, &request);
        close(fd);
        return status == 0 && decoder.available_rings == 0;
    }
    return false;
}

/// rocJpegCreate() is slow, so handles are kept for later decoders on the same device.
class RocJpegHandlePool
{
public:
    static RocJpegHandlePool& instance()
    {
        static RocJpegHandlePool pool;
        return pool;
    }

    /// Returns null if the GPU has no JPEG decoder.
    RocJpegHandle acquire(int device_id)
    {
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            if (unsupported_.contains(device_id))
            {
                return nullptr;
            }
            auto& handles = idle_[device_id];
            if (!handles.empty())
            {
                RocJpegHandle handle = handles.back();
                handles.pop_back();
                return handle;
            }
        }
        // Without a decoder, rocJpegCreate() returns the same status as for other failures, so it is not asked.
        if (lacks_jpeg_decoder(device_id))
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            unsupported_.insert(device_id);
            return nullptr;
        }
        RocJpegHandle handle = nullptr;
        // A failed call can still return a handle. It is not destroyed, because rocJpegDestroy() before ROCm 10.4 then
        // uses an uninitialized VA-API context and can crash. Each failed call therefore leaks a descriptor of
        // /dev/dri/renderD* and about 4 MB of host memory.
        const RocJpegStatus status = rocJpegCreate(ROCJPEG_BACKEND_HARDWARE, device_id, &handle);
        if (status != ROCJPEG_STATUS_SUCCESS)
        {
            throw std::runtime_error(std::format(
                "rocJPEG could not open the JPEG decoder of GPU {} ({}). It needs access to /dev/dri/renderD* and ROCm's VA-API driver. If the environment variable LIBVA_DRIVER_NAME is set, unset it before importing cucim",
                device_id, rocJpegGetErrorName(status)));
        }
        return handle;
    }

    void release(int device_id, RocJpegHandle handle)
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        idle_[device_id].push_back(handle);
    }

private:
    RocJpegHandlePool() = default;
    ~RocJpegHandlePool()
    {
        for (auto& [device_id, handles] : idle_)
        {
            for (RocJpegHandle handle : handles)
            {
                rocJpegDestroy(handle);
            }
        }
    }

    std::mutex mutex_;
    std::unordered_map<int, std::vector<RocJpegHandle>> idle_;
    std::set<int> unsupported_; ///< GPUs without a JPEG decoder
};

ScopedHipDevice::ScopedHipDevice(int device_id)
{
    check_hip(hipGetDevice(&previous_), "getting the current device");
    if (device_id != previous_)
    {
        check_hip(hipSetDevice(device_id), "setting the device");
        changed_ = true;
    }
}

ScopedHipDevice::~ScopedHipDevice()
{
    if (changed_)
    {
        (void)hipSetDevice(previous_);
    }
}

RocJpegDecoder::RocJpegDecoder(int fd,
                               int device_id,
                               const uint8_t* jpegtable_data,
                               uint32_t jpegtable_size,
                               uint32_t tile_width,
                               uint32_t tile_height,
                               int jpeg_color_space,
                               uint32_t max_batch_size)
    : device_id_(device_id)
{
    reset(fd, jpegtable_data, jpegtable_size, tile_width, tile_height, jpeg_color_space, max_batch_size);
    if (device_id_ < 0)
    {
        check_hip(hipGetDevice(&device_id_), "getting the current device");
    }
    const ScopedHipDevice device(device_id_);

    try
    {
        check_hip(hipStreamCreateWithFlags(&stream_, hipStreamNonBlocking), "creating a stream");
        handle_ = RocJpegHandlePool::instance().acquire(device_id_);
        if (handle_)
        {
            check_rocjpeg(rocJpegGetDecoderCaps(handle_, &caps_), "querying the decoder");
        }
    }
    catch (...)
    {
        release();
        throw;
    }
}

RocJpegDecoder::~RocJpegDecoder()
{
    release();
}

void RocJpegDecoder::reset(int fd,
                           const uint8_t* jpegtable_data,
                           uint32_t jpegtable_size,
                           uint32_t tile_width,
                           uint32_t tile_height,
                           int jpeg_color_space,
                           uint32_t max_batch_size)
{
    fd_ = fd;
    jpegtable_.assign(jpegtable_data, jpegtable_data + jpegtable_size);
    tile_width_ = tile_width;
    tile_height_ = tile_height;
    jpeg_color_space_ = jpeg_color_space;
    tiles_per_submission_ = std::clamp(max_batch_size, 1u, kMaxTilesPerSubmission);
}

void RocJpegDecoder::free_buffer()
{
    for (RocJpegStreamHandle jpeg_stream : jpeg_streams_)
    {
        rocJpegStreamDestroy(jpeg_stream);
    }
    jpeg_streams_.clear();
    if (staging_)
    {
        (void)hipFree(staging_);
        staging_ = nullptr;
        staging_size_ = 0;
    }
}

void RocJpegDecoder::release()
{
    free_buffer();
    if (stream_)
    {
        (void)hipStreamDestroy(stream_);
        stream_ = nullptr;
    }
    if (handle_)
    {
        RocJpegHandlePool::instance().release(device_id_, handle_);
        handle_ = nullptr;
    }
}

static RocJpegChromaSubsampling get_subsampling(const JpegHeader& header)
{
    if (header.sampling[1] != 0x11 || header.sampling[2] != 0x11)
    {
        return ROCJPEG_CSS_UNKNOWN;
    }
    switch (header.sampling[0])
    {
    case 0x11:
        return ROCJPEG_CSS_444;
    case 0x12:
        return ROCJPEG_CSS_440;
    case 0x21:
        return ROCJPEG_CSS_422;
    case 0x22:
        return ROCJPEG_CSS_420;
    case 0x41:
        return ROCJPEG_CSS_411;
    default:
        return ROCJPEG_CSS_UNKNOWN;
    }
}

/// Returns why the hardware cannot decode the stream, or an empty string if it can.
static std::string get_cpu_reason(const JpegHeader& header, bool has_decoder, const RocJpegDecodeCaps& caps, bool is_rgb)
{
    if (!has_decoder || !caps.is_supported)
    {
        return "the GPU has no JPEG decoder";
    }
    if (header.coding_process > 31 || !(caps.coding_process_mask & (1u << header.coding_process)))
    {
        return std::format("the GPU does not decode JPEG coding process SOF{}", header.coding_process);
    }
    if (header.precision != 8)
    {
        return std::format("the GPU does not decode {}-bit JPEG samples", header.precision);
    }
    if (header.num_components != static_cast<int>(kNumComponents))
    {
        return std::format("tiles with {} JPEG components are not decoded on the GPU", header.num_components);
    }
    if (header.num_scan_components != header.num_components)
    {
        return "the GPU does not decode JPEG components in separate scans";
    }
    if (header.width < caps.min_width || header.height < caps.min_height || header.width > caps.max_width ||
        header.height > caps.max_height)
    {
        return std::format("the GPU decodes JPEG images of {}x{} to {}x{} pixels, not {}x{}", caps.min_width,
                           caps.min_height, caps.max_width, caps.max_height, header.width, header.height);
    }
    const RocJpegChromaSubsampling subsampling = get_subsampling(header);
    if (subsampling == ROCJPEG_CSS_UNKNOWN || !(caps.subsampling_mask & (1u << subsampling)))
    {
        return std::format("the GPU does not decode JPEG sampling factors {:02x},{:02x},{:02x}", header.sampling[0],
                           header.sampling[1], header.sampling[2]);
    }
    if (is_rgb && subsampling != ROCJPEG_CSS_444)
    {
        return "RGB tiles with subsampled components are not decoded on the GPU";
    }
    if (!header.has_quantization_table || !header.has_huffman_table)
    {
        return "the JPEG stream has no quantization or Huffman table";
    }
    // A truncated scan can stall the hardware decoder.
    if (!header.has_end_marker)
    {
        return "the JPEG stream has no end marker";
    }
    return {};
}

void RocJpegDecoder::decode(const std::vector<Tile>& tiles)
{
    const ScopedHipDevice device(device_id_);

    std::vector<std::vector<uint8_t>> streams;
    std::vector<const Tile*> gpu_tiles;
    std::vector<uint8_t> tile_data;

    for (const Tile& tile : tiles)
    {
        tile_data.resize(tile.size);
        size_t done = 0;
        while (done < tile.size)
        {
            const ssize_t count = pread(fd_, tile_data.data() + done, tile.size - done, tile.offset + done);
            if (count <= 0)
            {
                throw std::runtime_error(std::format("Failed to read JPEG tile {}", tile.index));
            }
            done += count;
        }

        std::vector<uint8_t> stream =
            splice_jpeg_tables(jpegtable_.data(), jpegtable_.size(), tile_data.data(), tile_data.size());
        const JpegHeader header = parse_jpeg_header(stream.data(), stream.size());
        // The hardware decoder hangs on a stream without scan data.
        if (!header.valid || !header.has_scan_data)
        {
            throw std::runtime_error(std::format("JPEG tile {} is corrupt", tile.index));
        }
        if (header.width != tile_width_ || header.height != tile_height_)
        {
            throw std::runtime_error(std::format("JPEG tile {} has {}x{} pixels instead of {}x{}", tile.index,
                                                 header.width, header.height, tile_width_, tile_height_));
        }

        const std::string reason = get_cpu_reason(header, handle_ != nullptr, caps_, jpeg_color_space_ == kColorSpaceRGB);
        if (!reason.empty())
        {
            warn_cpu_decoding(reason);
            decode_on_cpu(tile, stream);
            continue;
        }

        gpu_tiles.push_back(&tile);
        streams.push_back(std::move(stream));
        if (gpu_tiles.size() == tiles_per_submission_)
        {
            decode_on_gpu(gpu_tiles, streams);
            gpu_tiles.clear();
            streams.clear();
        }
    }
    if (!gpu_tiles.empty())
    {
        decode_on_gpu(gpu_tiles, streams);
    }
    check_hip(hipStreamSynchronize(stream_), "waiting for decoded tiles");
}

void RocJpegDecoder::decode_on_gpu(const std::vector<const Tile*>& tiles, const std::vector<std::vector<uint8_t>>& streams)
{
    const bool is_rgb = jpeg_color_space_ == kColorSpaceRGB;
    const uint32_t row_size = tile_width_ * kNumComponents;

    // The earlier copies out of the staging buffer must finish before it is freed or written again.
    check_hip(hipStreamSynchronize(stream_), "waiting for decoded tiles");

    // One interleaved image, or three planes of the same total size
    const uint32_t padded_width = align_up(tile_width_, 64);
    const uint32_t staging_pitch = is_rgb ? padded_width : padded_width * kNumComponents;
    const size_t staging_plane_size = static_cast<size_t>(staging_pitch) * align_up(tile_height_, 16);
    const size_t image_size = is_rgb ? staging_plane_size * kNumComponents : staging_plane_size;
    const size_t staging_size = image_size * tiles_per_submission_;
    if (staging_size_ < staging_size)
    {
        free_buffer();
        check_hip(hipMalloc(reinterpret_cast<void**>(&staging_), staging_size), "allocating the decoder output");
        staging_size_ = staging_size;
    }

    while (jpeg_streams_.size() < tiles.size())
    {
        RocJpegStreamHandle jpeg_stream = nullptr;
        check_rocjpeg(rocJpegStreamCreate(&jpeg_stream), "creating a stream handle");
        jpeg_streams_.push_back(jpeg_stream);
    }

    std::vector<RocJpegImage> images(tiles.size());
    for (size_t i = 0; i < tiles.size(); ++i)
    {
        check_rocjpeg(rocJpegStreamParse(streams[i].data(), streams[i].size(), jpeg_streams_[i]),
                      std::format("parsing JPEG tile {}", tiles[i]->index));
        uint8_t* image = staging_ + i * image_size;
        for (uint32_t channel = 0; channel < (is_rgb ? kNumComponents : 1); ++channel)
        {
            images[i].channel[channel] = image + channel * staging_plane_size;
            images[i].pitch[channel] = staging_pitch;
        }
    }

    // The components of an RGB tile come out unconverted as the Y, U and V planes.
    RocJpegDecodeParams params{};
    params.output_format = is_rgb ? ROCJPEG_OUTPUT_YUV_PLANAR : ROCJPEG_OUTPUT_RGB;
    const std::vector<RocJpegDecodeParams> all_params(tiles.size(), params);
    const RocJpegStatus status = rocJpegDecodeBatched(
        handle_, jpeg_streams_.data(), static_cast<int>(tiles.size()), all_params.data(), images.data());
    if (status != ROCJPEG_STATUS_SUCCESS)
    {
        // Do not hand a decoder in an unknown state to the next user.
        rocJpegDestroy(handle_);
        handle_ = nullptr;
    }
    check_rocjpeg(status, std::format("decoding {} JPEG tiles", tiles.size()));

    for (size_t i = 0; i < tiles.size(); ++i)
    {
        const uint8_t* image = images[i].channel[0];
        if (is_rgb)
        {
            check_hip(interleave_planes(image, staging_plane_size, staging_pitch, tiles[i]->output, tile_width_,
                                        tile_height_, stream_),
                      "interleaving a tile");
        }
        else
        {
            check_hip(hipMemcpy2DAsync(tiles[i]->output, row_size, image, staging_pitch, row_size, tile_height_,
                                       hipMemcpyDeviceToDevice, stream_),
                      "copying a tile");
        }
    }
}

void RocJpegDecoder::decode_on_cpu(const Tile& tile, std::vector<uint8_t>& stream)
{
    std::vector<uint8_t> raster(static_cast<size_t>(tile_width_) * tile_height_ * kNumComponents);
    uint8_t* raster_ptr = raster.data();
    if (!decode_libjpeg(-1, stream.data(), 0, stream.size(), nullptr, 0, &raster_ptr,
                        cucim::io::Device(cucim::io::DeviceType::kCPU, -1), jpeg_color_space_))
    {
        throw std::runtime_error(std::format("Failed to decode JPEG tile {}", tile.index));
    }
    check_hip(hipMemcpy(tile.output, raster.data(), raster.size(), hipMemcpyHostToDevice), "uploading a tile");
}

} // namespace cuslide::jpeg
