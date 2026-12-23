#
# SPDX-License-Identifier: Apache-2.0
#
"""Tests for the preparation of the ROCm Python packages at import."""

import os
import sys
import types

import pytest

import cucim

NAME = "librocm_sysdeps_gallium"


def _fail(*args, **kwargs):
    # What rocm_sdk 10.2 raises if rocm-sdk-core is missing
    raise UnboundLocalError("cannot access local variable 'py_module'")


@pytest.fixture
def setup(tmp_path, monkeypatch):
    """Run the setup for a package built with a ROCm version."""

    def run(version, drivers=(NAME,), preload=lambda *a, **k: None):
        clara = tmp_path / "cucim" / "clara"
        clara.mkdir(parents=True)
        if version:
            (clara / "rocm_version.txt").write_text(f"{version}\n")
        library_dir = tmp_path / "rocm" / "lib"
        driver_dir = library_dir / "rocm_sysdeps" / "lib"
        driver_dir.mkdir(parents=True)
        for driver in drivers:
            (driver_dir / f"{driver}_drv_video.so").touch()
        rocm_sdk = types.SimpleNamespace(
            preload_libraries=preload,
            find_libraries=lambda name: [library_dir / f"lib{name}.so.1"],
        )
        monkeypatch.setitem(sys.modules, "rocm_sdk", rocm_sdk)
        monkeypatch.setattr(
            cucim, "__file__", str(clara.parent / "__init__.py")
        )
        cucim._setup_rocm()
        return os.environ.get("LIBVA_DRIVER_NAME")

    # setenv first, so that a value written by the setup is undone
    monkeypatch.setenv("LIBVA_DRIVER_NAME", "")
    monkeypatch.delenv("LIBVA_DRIVER_NAME")
    return run


@pytest.mark.parametrize(
    "version, drivers, expected",
    [
        ("10.2.0", [NAME], NAME),
        ("10.2.1", [NAME], NAME),
        ("10.2.0", [NAME, "radeonsi"], None),
        ("10.2.0", [], None),
        ("10.3.0", [NAME], None),
        ("10.20.0", [NAME], None),
        (None, [NAME], None),  # not built for AMD GPUs
    ],
)
def test_driver_name(setup, version, drivers, expected):
    assert setup(version, drivers) == expected


def test_driver_name_of_the_user_is_kept(setup, monkeypatch):
    monkeypatch.setenv("LIBVA_DRIVER_NAME", "radeonsi")
    assert setup("10.2.0") == "radeonsi"


def test_incomplete_rocm_packages_do_not_stop_the_import(setup):
    assert setup("10.2.0", preload=_fail) is None
