/*
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * The cuFile names cuCIM uses, on hipFile's types.
 *
 * The functions are the ones cufile_stub.cpp defines; it forwards them to the
 * hipFile library it loads at run time.
 */
#pragma once

#include <cstdlib>

#include <hipfile.h>

#define CUDA_SUCCESS hipSuccess
#define CU_FILE_SUCCESS hipFileSuccess
#define CU_FILE_DRIVER_NOT_INITIALIZED hipFileDriverNotInitialized
#define CU_FILE_HANDLE_TYPE_OPAQUE_FD hipFileHandleTypeOpaqueFD

using CUfileError_t = hipFileError_t;
using CUfileOpError = hipFileOpError_t;
using CUfileHandle_t = hipFileHandle_t;
using CUfileDescr_t = hipFileDescr_t;
using CUfileDrvProps_t = hipFileDriverProps_t;

/// The message for a hipFile status.
const char* cufileop_status_error(CUfileOpError status);
#define CUFILE_ERRSTR(error) cufileop_status_error(static_cast<CUfileOpError>(std::abs(error)))

extern "C"
{
    CUfileError_t cuFileHandleRegister(CUfileHandle_t* fh, CUfileDescr_t* descr);
    void cuFileHandleDeregister(CUfileHandle_t fh);
    CUfileError_t cuFileBufRegister(const void* devPtr_base, size_t length, int flags);
    CUfileError_t cuFileBufDeregister(const void* devPtr_base);
    ssize_t cuFileRead(CUfileHandle_t fh, void* devPtr_base, size_t size, off_t file_offset, off_t devPtr_offset);
    ssize_t cuFileWrite(CUfileHandle_t fh, const void* devPtr_base, size_t size, off_t file_offset, off_t devPtr_offset);
    CUfileError_t cuFileDriverOpen(void);
    CUfileError_t cuFileDriverClose(void);
    CUfileError_t cuFileDriverGetProperties(CUfileDrvProps_t* props);
    CUfileError_t cuFileDriverSetPollMode(bool poll, size_t poll_threshold_size);
    CUfileError_t cuFileDriverSetMaxDirectIOSize(size_t max_direct_io_size);
    CUfileError_t cuFileDriverSetMaxCacheSize(size_t max_cache_size);
    CUfileError_t cuFileDriverSetMaxPinnedMemSize(size_t max_pinned_size);
}
