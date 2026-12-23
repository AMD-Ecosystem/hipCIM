/*
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * The nvImageCodec names that the cuslide2 headers use.
 *
 * ROCm has no counterpart of nvImageCodec. In a HIP build this directory is on the include path instead of the
 * nvImageCodec one, and src/cuslide/nvimgcodec/hip_*.cpp implement what the headers declare.
 */
#pragma once

typedef struct nvimgcodecCodeStream* nvimgcodecCodeStream_t;
typedef struct nvimgcodecInstance* nvimgcodecInstance_t;
typedef struct nvimgcodecDecoder* nvimgcodecDecoder_t;

enum
{
    NVIMGCODEC_METADATA_KIND_TIFF_TAG = 1,
    NVIMGCODEC_METADATA_KIND_MED_APERIO = 5,
    NVIMGCODEC_METADATA_KIND_MED_PHILIPS = 6,
    NVIMGCODEC_METADATA_KIND_MED_VENTANA = 7,
    NVIMGCODEC_METADATA_KIND_MED_LEICA = 8,
    NVIMGCODEC_METADATA_KIND_MED_TRESTLE = 9
};
