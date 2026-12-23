/*
 * SPDX-License-Identifier: Apache-2.0
 */

#include <catch2/catch_test_macros.hpp>
#include <cucim/dynlib/helper.h>

#include <dlfcn.h>

#include <cstddef>
#include <string>
#include <vector>

namespace dynlib = cucim::dynlib;

namespace
{
constexpr const char* kLibrary = "libc.so.6";
constexpr const char* kMissing = "libcucim_no_such_library.so";

bool has_strlen(dynlib::LibraryHandle handle)
{
    using Strlen = std::size_t (*)(const char*);
    auto length = dynlib::get_library_symbol<Strlen>(handle, "strlen");
    return length && length("cucim") == 5;
}
} // namespace

TEST_CASE("dynlib::load_library opens a library by name", "[test_dynlib.cpp]")
{
    // -1 asks for the default mode
    for (int mode : { -1, RTLD_LAZY, RTLD_NOW | RTLD_LOCAL })
    {
        dynlib::LibraryHandle handle = dynlib::load_library(kLibrary, mode);
        REQUIRE(handle);
        CHECK(has_strlen(handle));
        dynlib::unload_library(handle);
    }

    dynlib::LibraryHandle handle = dynlib::load_library(kLibrary);
    REQUIRE(handle);
    CHECK(has_strlen(handle));
    dynlib::unload_library(handle);
}

TEST_CASE("dynlib::load_library opens the first library of a list that loads", "[test_dynlib.cpp]")
{
    const std::vector<const char*> names{ kMissing, kLibrary };
    for (dynlib::LibraryHandle handle :
         { dynlib::load_library(names), dynlib::load_library(names, -1), dynlib::load_library(names, RTLD_NOW),
           dynlib::load_library({ kMissing, kLibrary }), dynlib::load_library({ kMissing, kLibrary }, RTLD_LAZY) })
    {
        REQUIRE(handle);
        CHECK(has_strlen(handle));
        dynlib::unload_library(handle);
    }

    CHECK(dynlib::load_library(std::vector<const char*>{ kMissing, kMissing }) == nullptr);
    CHECK(dynlib::load_library(std::vector<const char*>{}) == nullptr);
}

TEST_CASE("dynlib reports errors and accepts a null handle", "[test_dynlib.cpp]")
{
    dynlib::get_last_load_library_error();
    CHECK(dynlib::load_library(kMissing) == nullptr);
    CHECK(dynlib::get_last_load_library_error().find(kMissing) != std::string::npos);
    CHECK(dynlib::get_last_load_library_error().empty());

    dynlib::unload_library(nullptr);
    CHECK(dynlib::get_last_load_library_error().empty());
}
