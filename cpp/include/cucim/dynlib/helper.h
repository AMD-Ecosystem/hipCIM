/*
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include "cucim/macros/defines.h"

#include <dlfcn.h>

#include <string>
#include <vector>

/**
 * Loading shared libraries at run time.
 */
namespace cucim::dynlib
{

using LibraryHandle = void*;

/// Open *name* with the dlopen() *flags*; -1 means RTLD_LAZY. Returns nullptr on failure.
inline LibraryHandle load_library(const char* name, int flags = -1)
{
    return dlopen(name, flags == -1 ? RTLD_LAZY : flags);
}

/// Open the first library of *names* that loads. Returns nullptr if none does.
inline LibraryHandle load_library(const std::vector<const char*>& names, int flags = -1)
{
    for (const char* name : names)
    {
        if (LibraryHandle handle = load_library(name, flags))
        {
            return handle;
        }
    }
    return nullptr;
}

/// Look up *name* as the function pointer type T. Returns nullptr if the library does not have it.
template <typename T>
T get_library_symbol(LibraryHandle handle, const char* name)
{
    return reinterpret_cast<T>(dlsym(handle, name));
}

/// Close *handle*. Does nothing for nullptr.
inline void unload_library(LibraryHandle handle)
{
    if (handle)
    {
        dlclose(handle);
    }
}

/// The message of the last failed call on this thread; empty if there was none. Reading it clears it.
inline std::string get_last_load_library_error()
{
    const char* message = dlerror();
    return message ? message : "";
}

} // namespace cucim::dynlib
