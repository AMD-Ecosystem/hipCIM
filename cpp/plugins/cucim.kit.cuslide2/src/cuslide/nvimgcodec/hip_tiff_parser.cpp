/*
 * SPDX-License-Identifier: Apache-2.0
 */

// TiffFileParser for HIP builds, which reads the TIFF structure with libtiff.

#include "nvimgcodec_tiff_parser.h"

#include <fcntl.h>
#include <sys/stat.h>

#include <algorithm>
#include <bit>
#include <cstdarg>
#include <cstdio>
#include <format>
#include <memory>
#include <string_view>
#include <type_traits>

#include <tiffio.h>

#include "hip_code_stream.h"

namespace cuslide2::nvimgcodec
{

// Compression schemes of JPEG 2000 that libtiff does not name
constexpr uint16_t kCompressionAperioYCbCr = 33003;
constexpr uint16_t kCompressionAperioRGB = 33005;

/// The last error of libtiff in this thread.
static thread_local std::string libtiff_error;

static void record_libtiff_error(const char* /*module*/, const char* format, va_list arguments)
{
    char message[512];
    vsnprintf(message, sizeof(message), format, arguments);
    libtiff_error = message;
}

/// Keeps libtiff from printing. It would report tags and compression schemes it does not know, which are no problem
/// here. This changes only the copy of libtiff in this plugin.
static void silence_libtiff()
{
    static const bool is_silent = []() {
        TIFFSetWarningHandler(nullptr);
        TIFFSetErrorHandler(record_libtiff_error);
        return true;
    }();
    (void)is_silent;
}

/// Reads a tag with a single value of type T, also if libtiff does not know the tag.
template <typename T>
static bool get_field(::TIFF* tif, uint32_t tag, T& value)
{
    const TIFFField* field = TIFFFindField(tif, tag, TIFF_ANY);
    if (!field)
    {
        return false;
    }
    if (!TIFFFieldPassCount(field))
    {
        return TIFFGetField(tif, tag, &value) == 1;
    }
    if constexpr (std::is_same_v<T, uint16_t>)
    {
        // A tag that libtiff does not know, such as the predictor of a compression scheme it was built without
        uint32_t count = 0;
        const uint16_t* data = nullptr;
        if (TIFFFieldReadCount(field) == TIFF_VARIABLE2 && TIFFFieldDataType(field) == TIFF_SHORT &&
            TIFFGetField(tif, tag, &count, &data) == 1 && count > 0)
        {
            value = data[0];
            return true;
        }
    }
    return false;
}

template <typename T>
static void add_tag(::TIFF* tif, uint32_t tag, const char* name, IfdInfo& ifd_info)
{
    T value{};
    if (!get_field(tif, tag, value))
    {
        return;
    }
    if constexpr (std::is_same_v<T, const char*>)
    {
        if (value && *value)
        {
            ifd_info.tiff_tags[name] = std::string(value);
        }
    }
    else if constexpr (std::is_same_v<T, float>)
    {
        ifd_info.tiff_tags[name] = static_cast<double>(value);
    }
    else
    {
        ifd_info.tiff_tags[name] = value;
    }
}

static void read_tags(::TIFF* tif, IfdInfo& ifd_info)
{
    add_tag<uint32_t>(tif, TIFFTAG_SUBFILETYPE, "SUBFILETYPE", ifd_info);
    add_tag<uint32_t>(tif, TIFFTAG_IMAGEWIDTH, "IMAGEWIDTH", ifd_info);
    add_tag<uint32_t>(tif, TIFFTAG_IMAGELENGTH, "IMAGELENGTH", ifd_info);
    add_tag<uint16_t>(tif, TIFFTAG_BITSPERSAMPLE, "BITSPERSAMPLE", ifd_info);
    add_tag<uint16_t>(tif, TIFFTAG_COMPRESSION, "COMPRESSION", ifd_info);
    add_tag<uint16_t>(tif, TIFFTAG_PHOTOMETRIC, "PHOTOMETRIC", ifd_info);
    add_tag<const char*>(tif, TIFFTAG_IMAGEDESCRIPTION, "IMAGEDESCRIPTION", ifd_info);
    add_tag<const char*>(tif, TIFFTAG_MAKE, "MAKE", ifd_info);
    add_tag<const char*>(tif, TIFFTAG_MODEL, "MODEL", ifd_info);
    add_tag<uint16_t>(tif, TIFFTAG_SAMPLESPERPIXEL, "SAMPLESPERPIXEL", ifd_info);
    add_tag<float>(tif, TIFFTAG_XRESOLUTION, "XRESOLUTION", ifd_info);
    add_tag<float>(tif, TIFFTAG_YRESOLUTION, "YRESOLUTION", ifd_info);
    add_tag<uint16_t>(tif, TIFFTAG_RESOLUTIONUNIT, "RESOLUTIONUNIT", ifd_info);
    add_tag<const char*>(tif, TIFFTAG_SOFTWARE, "SOFTWARE", ifd_info);
    add_tag<const char*>(tif, TIFFTAG_DATETIME, "DATETIME", ifd_info);
    add_tag<uint32_t>(tif, TIFFTAG_TILEWIDTH, "TILEWIDTH", ifd_info);
    add_tag<uint32_t>(tif, TIFFTAG_TILELENGTH, "TILELENGTH", ifd_info);
    add_tag<uint16_t>(tif, TIFFTAG_SAMPLEFORMAT, "SAMPLEFORMAT", ifd_info);

    uint16_t subifd_count = 0;
    const uint64_t* subifds = nullptr;
    if (TIFFGetField(tif, TIFFTAG_SUBIFD, &subifd_count, &subifds) == 1 && subifd_count > 0)
    {
        ifd_info.tiff_tags["SUBIFD"] = std::vector<uint64_t>(subifds, subifds + subifd_count);
    }
}

/// Recognizes the scanner vendors that nvImageCodec reports.
static void read_vendor_metadata(::TIFF* tif, IfdInfo& ifd_info)
{
    const std::string& description = ifd_info.image_description;
    const auto tag = ifd_info.tiff_tags.find("SOFTWARE");
    const std::string software =
        tag != ifd_info.tiff_tags.end() ? std::get<std::string>(tag->second) : std::string();
    uint32_t xmp_size = 0;
    const char* xmp_data = nullptr;
    std::string_view xmp;
    if (TIFFGetField(tif, TIFFTAG_XMLPACKET, &xmp_size, &xmp_data) == 1 && xmp_data)
    {
        xmp = { xmp_data, xmp_size };
    }

    auto add = [&ifd_info](int kind, std::string_view data) {
        ifd_info.metadata_blobs[kind] = { 0, std::vector<uint8_t>(data.begin(), data.end()) };
    };
    if (description.starts_with("Aperio"))
    {
        add(NVIMGCODEC_METADATA_KIND_MED_APERIO, description);
    }
    else if (software.starts_with("Philips") && description.find("DPUfsImport") != std::string::npos)
    {
        add(NVIMGCODEC_METADATA_KIND_MED_PHILIPS, description);
    }
    else if (xmp.find("<iScan") != std::string_view::npos)
    {
        add(NVIMGCODEC_METADATA_KIND_MED_VENTANA, xmp);
    }
    else if (description.find("http://www.leica-microsystems.com/scn/") != std::string::npos)
    {
        add(NVIMGCODEC_METADATA_KIND_MED_LEICA, description);
    }
    else if (software.starts_with("MedScan"))
    {
        add(NVIMGCODEC_METADATA_KIND_MED_TRESTLE, description);
    }
}

/// Returns why the decoder cannot read the pixels, or an empty string if it can.
static std::string get_unsupported_reason(const nvimgcodecCodeStream& stream,
                                          uint16_t bits_per_sample,
                                          uint16_t fill_order)
{
    if (bits_per_sample != 8 && bits_per_sample != 16)
    {
        return std::format("{} bits per sample", bits_per_sample);
    }
    if (stream.photometric == PHOTOMETRIC_PALETTE)
    {
        return "a color palette";
    }
    switch (stream.compression)
    {
    case COMPRESSION_JPEG:
        if (bits_per_sample != 8)
        {
            return std::format("JPEG with {} bits per sample", bits_per_sample);
        }
        if (!stream.is_planar && stream.samples_per_pixel != 1 && stream.samples_per_pixel != 3)
        {
            return std::format("JPEG with {} samples per pixel", stream.samples_per_pixel);
        }
        return {};
    case kCompressionAperioYCbCr:
    case kCompressionAperioRGB:
    case COMPRESSION_JP2000:
        if (bits_per_sample != 8 || stream.is_planar || stream.samples_per_pixel != 3)
        {
            return "JPEG 2000 other than three interleaved 8-bit channels";
        }
        return {};
    case COMPRESSION_NONE:
    case COMPRESSION_LZW:
    case COMPRESSION_ADOBE_DEFLATE:
    case COMPRESSION_DEFLATE:
        break;
    default:
        return std::format("compression {}", stream.compression);
    }
    if (stream.photometric == PHOTOMETRIC_YCBCR)
    {
        return "YCbCr samples without JPEG compression";
    }
    if (fill_order != FILLORDER_MSB2LSB)
    {
        return std::format("fill order {}", fill_order);
    }
    if (stream.compression != COMPRESSION_NONE && stream.predictor != 1 && stream.predictor != 2)
    {
        return std::format("predictor {}", stream.predictor);
    }
    return {};
}

/// Describes the pixels of the current directory. Returns false if the directory has no usable image.
static bool read_code_stream(::TIFF* tif, nvimgcodecCodeStream& stream, uint16_t& bits_per_sample)
{
    uint16_t planar_config = PLANARCONFIG_CONTIG;
    uint16_t fill_order = FILLORDER_MSB2LSB;
    get_field(tif, TIFFTAG_IMAGEWIDTH, stream.width);
    get_field(tif, TIFFTAG_IMAGELENGTH, stream.height);
    get_field(tif, TIFFTAG_COMPRESSION, stream.compression);
    get_field(tif, TIFFTAG_PHOTOMETRIC, stream.photometric);
    get_field(tif, TIFFTAG_PREDICTOR, stream.predictor);
    TIFFGetFieldDefaulted(tif, TIFFTAG_BITSPERSAMPLE, &bits_per_sample);
    TIFFGetFieldDefaulted(tif, TIFFTAG_SAMPLESPERPIXEL, &stream.samples_per_pixel);
    TIFFGetFieldDefaulted(tif, TIFFTAG_PLANARCONFIG, &planar_config);
    TIFFGetFieldDefaulted(tif, TIFFTAG_FILLORDER, &fill_order);
    stream.is_tiled = TIFFIsTiled(tif);
    if (stream.is_tiled)
    {
        get_field(tif, TIFFTAG_TILEWIDTH, stream.tile_width);
        get_field(tif, TIFFTAG_TILELENGTH, stream.tile_height);
    }
    else
    {
        stream.tile_width = stream.width;
        TIFFGetFieldDefaulted(tif, TIFFTAG_ROWSPERSTRIP, &stream.tile_height);
        stream.tile_height = std::min(stream.tile_height, stream.height);
    }
    if (stream.width == 0 || stream.height == 0 || stream.tile_width == 0 || stream.tile_height == 0 ||
        stream.samples_per_pixel == 0)
    {
        return false;
    }

    stream.bytes_per_sample = std::max(1, (bits_per_sample + 7) / 8);
    stream.is_planar = planar_config == PLANARCONFIG_SEPARATE && stream.samples_per_pixel > 1;
    stream.swap_bytes = TIFFIsBigEndian(tif) != (std::endian::native == std::endian::big);

    uint32_t tables_size = 0;
    const uint8_t* tables = nullptr;
    if (stream.compression == COMPRESSION_JPEG && TIFFGetField(tif, TIFFTAG_JPEGTABLES, &tables_size, &tables) == 1 &&
        tables)
    {
        stream.jpeg_tables.assign(tables, tables + tables_size);
    }

    const uint32_t count = stream.is_tiled ? TIFFNumberOfTiles(tif) : TIFFNumberOfStrips(tif);
    const uint64_t* offsets = nullptr;
    const uint64_t* byte_counts = nullptr;
    if (TIFFGetField(tif, stream.is_tiled ? TIFFTAG_TILEOFFSETS : TIFFTAG_STRIPOFFSETS, &offsets) != 1 || !offsets ||
        TIFFGetField(tif, stream.is_tiled ? TIFFTAG_TILEBYTECOUNTS : TIFFTAG_STRIPBYTECOUNTS, &byte_counts) != 1 ||
        !byte_counts)
    {
        return false;
    }
    stream.offsets.assign(offsets, offsets + count);
    stream.byte_counts.assign(byte_counts, byte_counts + count);

    stream.unsupported = get_unsupported_reason(stream, bits_per_sample, fill_order);
    return true;
}

static const char* get_codec_name(uint16_t compression)
{
    switch (compression)
    {
    case COMPRESSION_JPEG:
        return "jpeg";
    case kCompressionAperioYCbCr:
    case kCompressionAperioRGB:
    case COMPRESSION_JP2000:
        return "jpeg2000";
    default:
        return "tiff";
    }
}

TiffFileParser::TiffFileParser(const std::string& file_path)
    : file_path_(file_path), initialized_(false), main_code_stream_(nullptr)
{
    auto file = std::make_unique<nvimgcodecCodeStream>();
    file->fd = ::open(file_path.c_str(), O_RDONLY | O_CLOEXEC);
    file->owns_fd = true;
    struct stat status{};
    if (file->fd < 0 || fstat(file->fd, &status) != 0)
    {
        throw std::runtime_error(std::format("Failed to open {}", file_path));
    }
    file->file_size = status.st_size;
    main_code_stream_ = file.get();

    if (!parse_tiff_structure())
    {
        throw std::runtime_error(parse_error_);
    }
    file.release();
    initialized_ = true;
}

TiffFileParser::~TiffFileParser()
{
    for (IfdInfo& ifd_info : ifd_infos_)
    {
        delete ifd_info.sub_code_stream;
    }
    delete main_code_stream_;
}

bool TiffFileParser::parse_tiff_structure()
{
    silence_libtiff();
    libtiff_error.clear();
    const std::unique_ptr<::TIFF, decltype(&TIFFClose)> tif(TIFFOpen(file_path_.c_str(), "r"), &TIFFClose);
    if (!tif)
    {
        parse_error_ = std::format("libtiff cannot read {}: {}", file_path_, libtiff_error);
        return false;
    }

    bool is_readable = true;
    uint32_t index = 0;
    while (true)
    {
        if (is_readable)
        {
            auto stream = std::make_unique<nvimgcodecCodeStream>();
            stream->fd = main_code_stream_->fd;
            stream->file_size = main_code_stream_->file_size;
            uint16_t bits_per_sample = 1;
            if (read_code_stream(tif.get(), *stream, bits_per_sample))
            {
                IfdInfo ifd_info;
                ifd_info.index = index;
                ifd_info.width = stream->width;
                ifd_info.height = stream->height;
                ifd_info.num_channels = stream->samples_per_pixel;
                ifd_info.bits_per_sample = stream->bytes_per_sample * 8;
                ifd_info.codec = get_codec_name(stream->compression);
                ifd_info.sub_code_stream = stream.get();
                read_tags(tif.get(), ifd_info);
                if (!stream->jpeg_tables.empty())
                {
                    ifd_info.tiff_tags["JPEGTABLES"] = stream->jpeg_tables;
                }
                const auto description = ifd_info.tiff_tags.find("IMAGEDESCRIPTION");
                if (description != ifd_info.tiff_tags.end())
                {
                    ifd_info.image_description = std::get<std::string>(description->second);
                }
                read_vendor_metadata(tif.get(), ifd_info);
                ifd_infos_.push_back(std::move(ifd_info));
                stream.release();
            }
        }
        if (TIFFLastDirectory(tif.get()))
        {
            break;
        }
        // Skip a directory that cannot be read, but stop if there is no way past it.
        const uint64_t offset = TIFFCurrentDirOffset(tif.get());
        is_readable = TIFFReadDirectory(tif.get());
        if (!is_readable && TIFFCurrentDirOffset(tif.get()) == offset)
        {
            break;
        }
        ++index;
    }

    if (ifd_infos_.empty())
    {
        parse_error_ = std::format("{} has no readable image", file_path_);
        return false;
    }

    // Aperio and Philips files leave out tiles without tissue, which are white.
    const auto& vendor = ifd_infos_[0].metadata_blobs;
    if (vendor.contains(NVIMGCODEC_METADATA_KIND_MED_APERIO) || vendor.contains(NVIMGCODEC_METADATA_KIND_MED_PHILIPS))
    {
        for (IfdInfo& ifd_info : ifd_infos_)
        {
            ifd_info.sub_code_stream->background = 0xFF;
        }
    }
    return true;
}

const IfdInfo& TiffFileParser::get_ifd(uint32_t index) const
{
    if (index >= ifd_infos_.size())
    {
        throw std::out_of_range(std::format("IFD index {} out of range (have {} IFDs)", index, ifd_infos_.size()));
    }
    return ifd_infos_[index];
}

std::string TiffFileParser::get_tiff_tag(uint32_t ifd_index, const std::string& tag_name) const
{
    if (ifd_index >= ifd_infos_.size())
    {
        return "";
    }
    const auto& tags = ifd_infos_[ifd_index].tiff_tags;
    const auto tag = tags.find(tag_name);
    if (tag == tags.end())
    {
        return "";
    }
    return std::visit(
        [](const auto& value) -> std::string {
            using T = std::decay_t<decltype(value)>;
            if constexpr (std::is_same_v<T, std::monostate>)
            {
                return "";
            }
            else if constexpr (std::is_same_v<T, std::string>)
            {
                return value;
            }
            else if constexpr (std::is_arithmetic_v<T>)
            {
                return std::format("{}", value);
            }
            else if constexpr (sizeof(typename T::value_type) == 1)
            {
                return std::format("[{} bytes]", value.size());
            }
            else
            {
                std::string result;
                for (const auto& item : value)
                {
                    result += std::format("{}{}", result.empty() ? "" : ",", item);
                }
                return result;
            }
        },
        tag->second);
}

int TiffFileParser::get_subfile_type(uint32_t ifd_index) const
{
    const std::string value = get_tiff_tag(ifd_index, "SUBFILETYPE");
    return value.empty() ? -1 : static_cast<int>(std::stoul(value));
}

std::vector<int> TiffFileParser::query_metadata_kinds(uint32_t ifd_index) const
{
    std::vector<int> kinds;
    if (ifd_index < ifd_infos_.size())
    {
        if (!ifd_infos_[ifd_index].tiff_tags.empty())
        {
            kinds.push_back(NVIMGCODEC_METADATA_KIND_TIFF_TAG);
        }
        for (const auto& [kind, blob] : ifd_infos_[ifd_index].metadata_blobs)
        {
            kinds.push_back(kind);
        }
    }
    return kinds;
}

std::string TiffFileParser::get_detected_format() const
{
    for (const int kind : query_metadata_kinds(0))
    {
        switch (kind)
        {
        case NVIMGCODEC_METADATA_KIND_MED_APERIO:
            return "Aperio SVS";
        case NVIMGCODEC_METADATA_KIND_MED_PHILIPS:
            return "Philips TIFF";
        case NVIMGCODEC_METADATA_KIND_MED_VENTANA:
            return "Ventana BIF";
        case NVIMGCODEC_METADATA_KIND_MED_LEICA:
            return "Leica SCN";
        case NVIMGCODEC_METADATA_KIND_MED_TRESTLE:
            return "Trestle TIFF";
        default:
            break;
        }
    }
    return ifd_infos_.empty() ? "Unknown" : std::format("Generic TIFF ({})", ifd_infos_[0].codec);
}

} // namespace cuslide2::nvimgcodec
