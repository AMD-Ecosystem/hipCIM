/*
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace cuslide::jpeg
{

/// What a hardware decoder needs to know about a JPEG stream before it is submitted.
struct JpegHeader
{
    bool valid = false; ///< The marker segments up to the first scan are well formed.
    int coding_process = -1; ///< n of the SOFn marker.
    int precision = 0;
    int num_components = 0;
    int num_scan_components = 0; ///< Components in the first scan.
    uint32_t width = 0;
    uint32_t height = 0;
    uint8_t sampling[4] = {}; ///< Horizontal (high 4 bits) and vertical (low 4 bits) factors.
    bool has_quantization_table = false;
    bool has_huffman_table = false;
    bool has_scan_data = false; ///< At least one entropy-coded byte follows the first scan header.
    bool has_end_marker = false; ///< An end-of-image marker follows the scan data.
};

JpegHeader parse_jpeg_header(const uint8_t* data, size_t size);

/// Returns `tile` as a self-contained JPEG stream, with the content of the TIFF JPEGTables tag inserted.
std::vector<uint8_t> splice_jpeg_tables(const uint8_t* tables, size_t tables_size, const uint8_t* tile, size_t tile_size);

} // namespace cuslide::jpeg
