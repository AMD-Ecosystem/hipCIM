/*
 * SPDX-License-Identifier: Apache-2.0
 */

#include "jpeg_header.h"

namespace cuslide::jpeg
{

constexpr uint8_t kSOI = 0xD8;
constexpr uint8_t kEOI = 0xD9;
constexpr uint8_t kSOS = 0xDA;
constexpr uint8_t kDQT = 0xDB;
constexpr uint8_t kDHT = 0xC4;
constexpr uint8_t kJPG = 0xC8;
constexpr uint8_t kDAC = 0xCC;
constexpr uint8_t kTEM = 0x01;

static bool is_restart_marker(uint8_t marker)
{
    return marker >= 0xD0 && marker <= 0xD7;
}

static bool starts_with_soi(const uint8_t* data, size_t size)
{
    return size >= 2 && data[0] == 0xFF && data[1] == kSOI;
}

static void parse_scan_data(const uint8_t* data, size_t size, size_t pos, JpegHeader& header)
{
    while (pos < size)
    {
        if (data[pos] != 0xFF)
        {
            header.has_scan_data = true;
            ++pos;
            continue;
        }
        if (pos + 1 >= size)
        {
            return;
        }
        const uint8_t next = data[pos + 1];
        if (next == 0x00) // stuffed 0xFF data byte
        {
            header.has_scan_data = true;
            pos += 2;
        }
        else if (next == 0xFF) // fill byte
        {
            ++pos;
        }
        else if (is_restart_marker(next))
        {
            pos += 2;
        }
        else
        {
            header.has_end_marker = (next == kEOI);
            return;
        }
    }
}

JpegHeader parse_jpeg_header(const uint8_t* data, size_t size)
{
    JpegHeader header;
    if (!starts_with_soi(data, size))
    {
        return header;
    }

    size_t pos = 2;
    while (pos + 2 <= size)
    {
        if (data[pos] != 0xFF)
        {
            return header;
        }
        const uint8_t marker = data[pos + 1];
        if (marker == 0xFF) // fill byte
        {
            ++pos;
            continue;
        }
        pos += 2;
        if (marker == kTEM || is_restart_marker(marker))
        {
            continue;
        }
        if (marker == kSOI || marker == kEOI || pos + 2 > size)
        {
            return header;
        }

        const size_t length = (static_cast<size_t>(data[pos]) << 8) | data[pos + 1];
        if (length < 2 || length > size - pos)
        {
            return header;
        }
        const uint8_t* segment = data + pos + 2;
        const size_t segment_size = length - 2;
        pos += length;

        if (marker == kDQT)
        {
            header.has_quantization_table = true;
        }
        else if (marker == kDHT)
        {
            header.has_huffman_table = true;
        }
        else if (marker >= 0xC0 && marker <= 0xCF && marker != kJPG && marker != kDAC)
        {
            if (header.coding_process >= 0 || segment_size < 6 || segment_size < 6 + 3 * size_t{ segment[5] })
            {
                return header;
            }
            header.coding_process = marker - 0xC0;
            header.precision = segment[0];
            header.height = (static_cast<uint32_t>(segment[1]) << 8) | segment[2];
            header.width = (static_cast<uint32_t>(segment[3]) << 8) | segment[4];
            header.num_components = segment[5];
            for (int i = 0; i < header.num_components && i < 4; ++i)
            {
                header.sampling[i] = segment[6 + 3 * i + 1];
            }
        }
        else if (marker == kSOS)
        {
            if (header.coding_process < 0 || segment_size < 1)
            {
                return header;
            }
            header.num_scan_components = segment[0];
            header.valid = true;
            parse_scan_data(data, size, pos, header);
            return header;
        }
    }
    return header;
}

std::vector<uint8_t> splice_jpeg_tables(const uint8_t* tables, size_t tables_size, const uint8_t* tile, size_t tile_size)
{
    // The tag holds an abbreviated stream: SOI, the table segments, EOI.
    if (!starts_with_soi(tables, tables_size) || !starts_with_soi(tile, tile_size))
    {
        return std::vector<uint8_t>(tile, tile + tile_size);
    }
    size_t tables_end = tables_size;
    if (tables_size >= 4 && tables[tables_size - 2] == 0xFF && tables[tables_size - 1] == kEOI)
    {
        tables_end -= 2;
    }

    std::vector<uint8_t> stream;
    stream.reserve(tables_end + tile_size - 2);
    stream.insert(stream.end(), tables, tables + tables_end);
    stream.insert(stream.end(), tile + 2, tile + tile_size);
    return stream;
}

} // namespace cuslide::jpeg
