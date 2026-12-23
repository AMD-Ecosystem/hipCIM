#
# SPDX-License-Identifier: Apache-2.0
#
"""Tests for JPEG tiles that cuslide decodes with rocJPEG (HIP builds)."""

import subprocess
import sys
import threading

import numpy as np
import pytest

from ...util.io import open_image_cucim

cp = pytest.importorskip("cupy")
imagecodecs = pytest.importorskip("imagecodecs")
tifffile = pytest.importorskip("tifffile")

if not cp.cuda.runtime.is_hip:
    pytest.skip("rocJPEG is used on ROCm only", allow_module_level=True)

SIZE = 1024
SUBSAMPLING = {"444": (1, 1), "422": (2, 1), "420": (2, 2)}

# The inverse DCT and the color conversion of rocJPEG and libjpeg-turbo round
# differently, which gives differences of up to 3. With 4:2:2 and 4:2:0 the
# decoders also upsample chroma differently: libjpeg-turbo interpolates and
# rocJPEG repeats the samples. At a sharp color edge that can exceed 100, so the
# test image has sharp luma, but chroma that changes slowly.
MAX_DIFFERENCE = {"rgb": 3, "444": 3, "422": 4, "420": 4}
MAX_MEAN_DIFFERENCE = 0.1


def _make_image(size):
    """Gray noise on top of slow color gradients; every tile is different."""
    y, x = np.mgrid[:size, :size] / size
    gradients = np.stack([x, y, 1 - (x + y) / 2], axis=-1)
    noise = np.random.default_rng(0).integers(-40, 40, (size, size, 1))
    return (64 + 128 * gradients + noise).astype(np.uint8)


def _split_jpeg(stream):
    """Move the DQT and DHT segments of a JPEG stream to a tables stream."""
    tables, rest = b"\xff\xd8", b"\xff\xd8"
    position = 2
    while stream[position + 1] != 0xDA:  # SOS
        end = position + 2
        end += int.from_bytes(stream[end : end + 2], "big")
        segment = stream[position:end]
        if segment[1] in (0xDB, 0xC4):
            tables += segment
        else:
            rest += segment
        position = end
    return tables + b"\xff\xd9", rest + stream[position:]


def _encode_tiles(image, tile, color):
    """Encode RGB pixels; partial tiles are padded with their edge pixels."""
    is_rgb = color == "rgb"
    padding = [(0, -length % tile) for length in image.shape[:2]] + [(0, 0)]
    image = np.pad(image, padding, mode="edge")
    for y in range(0, image.shape[0], tile):
        for x in range(0, image.shape[1], tile):
            yield imagecodecs.jpeg8_encode(
                image[y : y + tile, x : x + tile],
                level=90,
                colorspace="RGB",
                outcolorspace="RGB" if is_rgb else "YCBCR",
                subsampling="444" if is_rgb else color,
            )


def _write_tiff(path, image, tile, color, shared_tables=False):
    streams = list(_encode_tiles(image, tile, color))
    extratags = []
    if shared_tables:
        tables, streams = zip(*map(_split_jpeg, streams), strict=True)
        assert len(set(tables)) == 1
        extratags = [(347, 7, len(tables[0]), tables[0], True)]
    photometric = "rgb" if color == "rgb" else "ycbcr"
    tifffile.imwrite(
        path,
        iter(streams),
        shape=image.shape,
        dtype=image.dtype,
        tile=(tile, tile),
        photometric=photometric,
        compression="jpeg",
        compressionargs={"outcolorspace": photometric},  # sets the tag
        subsampling=SUBSAMPLING.get(color, (1, 1)),
        extratags=extratags,
    )
    with tifffile.TiffFile(path) as tiff:
        page = tiff.pages[0]
        assert page.photometric.name.lower() == photometric
        assert page.jpegtables == (tables[0] if shared_tables else None)
    return str(path)


def _to_numpy(region):
    if hasattr(region, "__cuda_array_interface__"):
        return cp.asnumpy(cp.asarray(region))
    return np.array(region)


def _read_both(path):
    """Read the whole image, then patches that cross tile borders."""
    results = []
    with open_image_cucim(path) as img:
        width, height = img.size("XY")
        size = min(200, width // 2)
        locations = [
            (int(x), int(y))
            for x, y in np.random.default_rng(1).integers(
                0, min(width, height) - size, (20, 2)
            )
        ]
        for device in ("cpu", "cuda"):
            whole = img.read_region(
                (0, 0), (width, height), device=device, num_workers=4
            )
            batches = img.read_region(
                locations,
                (size, size),
                batch_size=5,
                num_workers=4,
                device=device,
            )
            results.append(
                [_to_numpy(whole)] + [_to_numpy(batch) for batch in batches]
            )
    assert [a.shape for a in results[0]] == [a.shape for a in results[1]]
    return results


def _assert_close(path, color):
    for expected, actual in zip(*_read_both(path), strict=True):
        difference = np.abs(expected.astype(int) - actual.astype(int))
        assert difference.max() <= MAX_DIFFERENCE[color]
        assert difference.mean() <= MAX_MEAN_DIFFERENCE


@pytest.mark.parametrize("tile", [240, 256])
@pytest.mark.parametrize("color", ["rgb", "444", "422", "420"])
def test_gpu_pixels_match_cpu(tmp_path, color, tile):
    path = _write_tiff(tmp_path / "x.tif", _make_image(SIZE), tile, color)
    _assert_close(path, color)


@pytest.mark.parametrize("color", ["rgb", "420"])
def test_gpu_pixels_match_cpu_with_shared_tables(tmp_path, color):
    path = _write_tiff(
        tmp_path / "x.tif", _make_image(SIZE), 256, color, shared_tables=True
    )
    _assert_close(path, color)


def test_small_tiles_are_decoded_on_cpu(tmp_path):
    # The hardware decodes images of at least 64x64 pixels.
    path = _write_tiff(tmp_path / "x.tif", _make_image(480), 48, "420")
    for expected, actual in zip(*_read_both(path), strict=True):
        np.testing.assert_array_equal(actual, expected)


# Runs in a child process, because a read that hangs cannot be interrupted.
_READ_SCRIPT = """
import sys
import cupy as cp
import numpy as np
from cucim import CuImage

path, locations, size, batch_size, num_workers = eval(sys.argv[1])
with CuImage(path) as img:
    whole = cp.asarray(
        img.read_region(
            (0, 0), tuple(img.size("XY")), device="cuda", num_workers=4
        )
    ).get()
    regions = img.read_region(
        locations, (size, size), batch_size=batch_size,
        num_workers=num_workers, device="cuda",
    )
    count = 0
    for region in regions:
        batch = cp.asarray(region).get().reshape(-1, size, size, 3)
        for patch in batch[: len(locations) - count]:
            x, y = locations[count]
            np.testing.assert_array_equal(
                patch, whole[y : y + size, x : x + size]
            )
            count += 1
    assert count == len(locations)
    # An iterator that is dropped early must not hang either.
    next(iter(img.read_region(
        locations, (size, size), batch_size=batch_size,
        num_workers=num_workers, device="cuda",
    )))
"""


def _random_locations(seed, count, limit):
    return np.random.default_rng(seed).integers(0, limit, (count, 2)).tolist()


@pytest.mark.parametrize(
    "locations, size, batch_size, num_workers",
    [
        pytest.param([(64 * i, 0) for i in range(10)], 64, 1, 1, id="row"),
        pytest.param([(0, 0)] * 20, 64, 1, 1, id="same_patch"),
        pytest.param([(0, 0)] * 100, 64, 4, 2, id="same_patch_batched"),
        pytest.param(
            [(i % 16 * 64, i // 16 * 64) for i in range(256)],
            64,
            3,
            4,
            id="grid",
        ),
        # Tiles come back after they were dropped from the tile cache.
        pytest.param(
            [(i % 2 * 768, i % 3 * 256) for i in range(200)],
            64,
            1,
            2,
            id="alternating",
        ),
        pytest.param(
            _random_locations(0, 300, SIZE - 64), 64, 1, 2, id="random_small"
        ),
        pytest.param(
            _random_locations(1, 100, SIZE - 600), 600, 2, 4, id="random_large"
        ),
    ],
)
def test_patches_that_share_tiles(
    tmp_path, locations, size, batch_size, num_workers
):
    path = _write_tiff(tmp_path / "x.tif", _make_image(SIZE), 256, "420")
    arguments = (path, locations, size, batch_size, num_workers)
    subprocess.run(
        [sys.executable, "-c", _READ_SCRIPT, repr(arguments)],
        check=True,
        timeout=60,
    )


def test_gpu_memory_follows_batch_size(tmp_path):
    # One patch overlaps up to four tiles of 48 MiB each. The limit is far from
    # the 6 GiB that a buffer for 128 tiles would take.
    path = _write_tiff(tmp_path / "x.tif", _make_image(4096), 4096, "420")
    done = threading.Event()

    def free_memory():
        return cp.cuda.runtime.memGetInfo()[0]

    with open_image_cucim(path) as img:
        initial = lowest = free_memory()

        def poll():
            nonlocal lowest
            while not done.is_set():
                lowest = min(lowest, free_memory())

        thread = threading.Thread(target=poll)
        thread.start()
        try:
            img.read_region((0, 0), (256, 256), device="cuda", num_workers=2)
        finally:
            done.set()
            thread.join()
    assert initial - lowest < 1024 * 2**20


# Runs in a child process: libva reads the variable when a decoder is created,
# and the failure used to end the process.
_WRONG_DRIVER_SCRIPT = """
import sys
from cucim import CuImage

path, batched = eval(sys.argv[1])
arguments = {"batch_size": 2, "num_workers": 2} if batched else {}
location = [(0, 0), (256, 0), (0, 256)] if batched else (0, 0)
for _ in range(2):
    try:
        with CuImage(path) as img:
            region = img.read_region(
                location, (256, 256), device="cuda", **arguments
            )
            if batched:
                list(region)
    except RuntimeError as error:
        print("error:", error)
    else:
        print("decoded")
print("done")
"""


@pytest.mark.parametrize("batched", [False, True], ids=["whole", "batched"])
def test_wrong_driver_name_raises(tmp_path, monkeypatch, batched):
    path = _write_tiff(tmp_path / "x.tif", _make_image(SIZE), 256, "420")

    def read():
        result = subprocess.run(
            [sys.executable, "-c", _WRONG_DRIVER_SCRIPT, repr((path, batched))],
            capture_output=True,
            text=True,
            timeout=60,
        )
        assert result.returncode == 0, result.stderr
        return [
            line
            for line in result.stdout.splitlines()
            if line.startswith(("error:", "decoded", "done"))
        ]

    monkeypatch.delenv("LIBVA_DRIVER_NAME", raising=False)
    assert read() == ["decoded", "decoded", "done"]

    monkeypatch.setenv("LIBVA_DRIVER_NAME", "no_such_driver")
    lines = read()
    if lines == ["decoded", "decoded", "done"]:
        pytest.skip("this rocJPEG ignores LIBVA_DRIVER_NAME")
    assert len(lines) == 3 and lines[-1] == "done", lines
    assert all("ROCJPEG_STATUS_NOT_INITIALIZED" in line for line in lines[:2])
