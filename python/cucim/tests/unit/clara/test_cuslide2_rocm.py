# SPDX-License-Identifier: Apache-2.0

"""Tests of the cuslide2 plugin on AMD GPUs.

A HIP build reads TIFF files with libtiff, rocJPEG and CPU codecs instead of
nvImageCodec. Each file is read on the CPU and on the GPU, with and without a
cache, and in batches. The pixels are compared with the source image and with
the default cuslide plugin.
"""

import json
import os
import subprocess
import sys
import zlib
from pathlib import Path

import numpy as np
import pytest

from .test_rocjpeg_decoding import _split_jpeg, _write_tiff

cp = pytest.importorskip("cupy")
tifffile = pytest.importorskip("tifffile")
imagecodecs = pytest.importorskip("imagecodecs")

if not cp.cuda.runtime.is_hip:
    pytest.skip("requires a ROCm build of CuPy", allow_module_level=True)

TILE = 128
HEIGHT, WIDTH = 300, 420  # not a multiple of the tile size

# x, y, width, height
REGIONS = {
    "whole": (0, 0, WIDTH, HEIGHT),
    "inside": (100, 70, 200, 150),
    "tile": (TILE, TILE, TILE, TILE),
    "corner": (WIDTH - 40, HEIGHT - 30, 40, 30),
    "right_border": (WIDTH - 50, HEIGHT - 60, 90, 100),
    "left_border": (-30, -20, 90, 80),
}
BATCH_SIZE = (64, 48)
BATCH_LOCATIONS = [(0, 0), (90, 100), (91, 101), (WIDTH - 20, 5), (-10, 200)]


def _find_plugin(name):
    from cucim.clara import _get_plugin_root

    plugins = sorted(Path(_get_plugin_root()).glob(f"cucim.kit.{name}@*.so"))
    return plugins[0].absolute() if plugins else None


if _find_plugin("cuslide2") is None:
    pytest.skip("cucim.kit.cuslide2 is not installed", allow_module_level=True)


def _make_image(channels=3, dtype=np.uint8):
    y, x = np.mgrid[:HEIGHT, :WIDTH]
    peak = np.iinfo(dtype).max
    planes = [
        0.5 + 0.4 * np.sin(x / 37.0 + k) * np.cos(y / 53.0 - k)
        for k in range(channels)
    ]
    image = (np.stack(planes, axis=-1) * peak).astype(dtype)
    return image if channels > 1 else image[..., 0]


def _tiled(image, path, **kwargs):
    if "photometric" not in kwargs:
        kwargs["photometric"] = "rgb" if image.ndim == 3 else "minisblack"
    tifffile.imwrite(path, image, tile=(TILE, TILE), **kwargs)


def _strips(image, path, **kwargs):
    kwargs.setdefault("photometric", "rgb")
    tifffile.imwrite(path, image, rowsperstrip=64, **kwargs)


def _planar(image, path, **kwargs):
    tifffile.imwrite(
        path,
        np.moveaxis(image, -1, 0),
        photometric="rgb",
        planarconfig="separate",
        tile=(TILE, TILE),
        **kwargs,
    )


def _ycbcr(rgb):
    r, g, b = np.moveaxis(rgb.astype(float), -1, 0)
    y = 0.299 * r + 0.587 * g + 0.114 * b
    planes = [y, 128 + (b - y) / 1.772, 128 + (r - y) / 1.402]
    return np.clip(np.rint(np.stack(planes, axis=-1)), 0, 255).astype(np.uint8)


def _aperio_ycbcr(image, path):
    # YCbCr samples without the transform that JPEG 2000 has for RGB
    _tiled(
        _ycbcr(image),
        path,
        photometric="ycbcr",
        compression=33003,
        compressionargs={"level": 0, "mct": False},
    )


def _encode_jpeg(pixels, color):
    """`color` is gray, rgb or the chroma subsampling of YCbCr."""
    if color == "gray":
        return imagecodecs.jpeg8_encode(pixels, level=95)
    return imagecodecs.jpeg8_encode(
        pixels,
        level=95,
        colorspace="RGB",
        outcolorspace="RGB" if color == "rgb" else "YCBCR",
        subsampling="444" if color == "rgb" else color,
    )


def _jpeg(image, path, color, strips=False, shared_tables=False):
    # Encoded here, because tifffile does not convert RGB to YCbCr
    photometric = {"gray": "minisblack", "rgb": "rgb"}.get(color, "ycbcr")
    options = {
        "photometric": photometric,
        "compression": "jpeg",
        "compressionargs": {"outcolorspace": photometric},  # sets the tag
        "shape": image.shape,
        "dtype": image.dtype,
    }
    if photometric == "ycbcr":
        options["subsampling"] = {"444": (1, 1), "420": (2, 2)}[color]
    if strips:
        parts = [image[y : y + 64] for y in range(0, HEIGHT, 64)]
        _strips(iter([_encode_jpeg(p, color) for p in parts]), path, **options)
        return
    padding = [(0, -length % TILE) for length in image.shape[:2]]
    padding += [(0, 0)] * (image.ndim - 2)
    padded = np.pad(image, padding, mode="edge")
    parts = [
        padded[y : y + TILE, x : x + TILE]
        for y in range(0, padded.shape[0], TILE)
        for x in range(0, padded.shape[1], TILE)
    ]
    streams = [_encode_jpeg(part, color) for part in parts]
    if shared_tables:
        tables, streams = zip(*map(_split_jpeg, streams), strict=True)
        options["extratags"] = [(347, 7, len(tables[0]), tables[0], True)]
    _tiled(iter(streams), path, **options)


def _with_empty_tile(description):
    def write(image, path):
        image[:TILE, :TILE] = 255 if description else 0
        _tiled(image, path, description=description, metadata=None)
        with tifffile.TiffFile(path, mode="r+") as tif:
            tags = tif.pages[0].tags
            offsets = list(tags["TileOffsets"].value)
            counts = list(tags["TileByteCounts"].value)
            offsets[0] = counts[0] = 0
            tags["TileOffsets"].overwrite(offsets)
            tags["TileByteCounts"].overwrite(counts)

    return write


def _args(writer, **kwargs):
    return lambda image, path: writer(image, path, **kwargs)


JPEG_2000 = {"compressionargs": {"level": 0}}

# name: (image, writer, tolerance, whether the cuslide plugin reads the file)
FILES = {
    "none": ((3,), _tiled, 0, True),
    "lzw": ((3,), _args(_tiled, compression="lzw"), 0, True),
    "lzw_predictor": (
        (3,),
        _args(_tiled, compression="lzw", predictor=True),
        0,
        True,
    ),
    "deflate": ((3,), _args(_tiled, compression="adobe_deflate"), 0, True),
    "deflate_predictor": (
        (3,),
        _args(_tiled, compression="adobe_deflate", predictor=True),
        0,
        False,
    ),
    "jpeg_420": ((3,), _args(_jpeg, color="420"), 12, True),
    "jpeg_444": ((3,), _args(_jpeg, color="444"), 8, True),
    "jpeg_rgb": ((3,), _args(_jpeg, color="rgb"), 8, True),
    "jpeg_tables": (
        (3,),
        _args(_jpeg, color="444", shared_tables=True),
        8,
        True,
    ),
    "jpeg_gray": ((1,), _args(_jpeg, color="gray"), 8, False),
    "jpeg_strips": ((3,), _args(_jpeg, color="444", strips=True), 8, False),
    "aperio_ycbcr": ((3,), _aperio_ycbcr, 2, True),
    "aperio_rgb": (
        (3,),
        _args(_tiled, compression=33005, **JPEG_2000),
        0,
        True,
    ),
    "jpeg2000": ((3,), _args(_tiled, compression=34712, **JPEG_2000), 0, False),
    "bigtiff": ((3,), _args(_tiled, bigtiff=True), 0, True),
    "gray": ((1,), _args(_tiled, compression="lzw"), 0, False),
    "rgba": ((4,), _args(_tiled, extrasamples=["unassalpha"]), 0, False),
    "strips": ((3,), _strips, 0, False),
    "strips_lzw_predictor": (
        (3,),
        _args(_strips, compression="lzw", predictor=True),
        0,
        False,
    ),
    "strips_deflate": (
        (3,),
        _args(_strips, compression="adobe_deflate"),
        0,
        False,
    ),
    "uint16": ((3, np.uint16), _args(_tiled, byteorder="<"), 0, False),
    "uint16_big_endian": (
        (3, np.uint16),
        _args(_tiled, byteorder=">", compression="lzw", predictor=True),
        0,
        False,
    ),
    "planar": ((3,), _args(_planar, compression="lzw"), 0, False),
    "planar_uint16": ((3, np.uint16), _planar, 0, False),
    "empty_tile": ((3,), _with_empty_tile(None), 0, True),
    "empty_tile_aperio": ((3,), _with_empty_tile("Aperio "), 0, True),
}

_READ_SCRIPT = """
import json, sys
import cupy as cp
import numpy as np
from cucim import CuImage

folder, names, regions, batch_size, locations, devices, output = json.loads(
    sys.argv[1]
)

def to_numpy(region, device):
    if device == "cuda":
        return cp.asnumpy(cp.asarray(region))
    return np.array(region)

result = {}
for name in names:
    for device in devices:
        for cache in ("nocache", "per_process"):
            CuImage.cache(cache, memory_capacity=64)
            image = CuImage(f"{folder}/{name}.tif")
            for key, (x, y, width, height) in regions.items():
                for repeat in range(1 if cache == "nocache" else 2):
                    region = image.read_region(
                        (x, y), (width, height), device=device
                    )
                    result[f"{name}|{device}|{cache}{repeat}|{key}"] = (
                        to_numpy(region, device)
                    )
        batches = image.read_region(
            locations, batch_size, device=device, batch_size=2, num_workers=2
        )
        result[f"{name}|{device}|batch"] = np.concatenate(
            [to_numpy(batch, device) for batch in batches]
        )
np.savez(output, **result)
"""


def _read(folder, names, plugin, devices):
    output = folder / f"{plugin}.npz"
    arguments = [
        str(folder),
        names,
        REGIONS,
        BATCH_SIZE,
        BATCH_LOCATIONS,
        devices,
        str(output),
    ]
    process = subprocess.run(
        [sys.executable, "-c", _READ_SCRIPT, json.dumps(arguments)],
        env=dict(os.environ, CUCIM_PLUGINS=str(_find_plugin(plugin))),
        capture_output=True,
        text=True,
        timeout=300,
    )
    assert process.returncode == 0, process.stderr[-4000:]
    with np.load(output) as arrays:
        return {key: arrays[key] for key in arrays}, process.stderr


@pytest.fixture(scope="module")
def pixels(tmp_path_factory):
    folder = tmp_path_factory.mktemp("cuslide2")
    images = {}
    for name, (image_args, write, _, _) in FILES.items():
        images[name] = _make_image(*image_args)
        write(images[name], folder / f"{name}.tif")
    cuslide2, messages = _read(folder, list(FILES), "cuslide2", ["cpu", "cuda"])
    names = [name for name, file in FILES.items() if file[3]]
    cuslide, _ = _read(folder, names, "cuslide", ["cpu"])
    return images, cuslide2, cuslide, messages


def _crop(image, x, y, width, height):
    """The expected region; pixels outside of the image are 0."""
    image = image.reshape(HEIGHT, WIDTH, -1)
    region = np.zeros((height, width, image.shape[2]), image.dtype)
    x0, y0 = max(x, 0), max(y, 0)
    x1, y1 = min(x + width, WIDTH), min(y + height, HEIGHT)
    region[y0 - y : y1 - y, x0 - x : x1 - x] = image[y0:y1, x0:x1]
    return region


def _max_difference(a, b):
    assert a.shape == b.shape
    assert a.dtype == b.dtype
    return np.abs(a.astype(int) - b.astype(int)).max()


@pytest.mark.parametrize("name", list(FILES))
def test_pixels(pixels, name):
    images, cuslide2, _, _ = pixels
    tolerance = FILES[name][2]
    expected = {
        key: _crop(images[name], *region) for key, region in REGIONS.items()
    }
    expected["batch"] = np.stack(
        [_crop(images[name], *xy, *BATCH_SIZE) for xy in BATCH_LOCATIONS]
    )
    checked = 0
    for key, region in cuslide2.items():
        if key.startswith(f"{name}|"):
            difference = _max_difference(region, expected[key.split("|")[-1]])
            assert difference <= tolerance, (key, difference)
            checked += 1
    assert checked == 2 * (3 * len(REGIONS) + 1)


@pytest.mark.parametrize("name", list(FILES))
def test_gpu_matches_cpu(pixels, name):
    _, cuslide2, _, _ = pixels
    # The hardware decoder rounds, and for 4:2:0 interpolates, differently from
    # libjpeg-turbo.
    tolerances = {"jpeg_420": 6, "jpeg_444": 3, "jpeg_tables": 3, "jpeg_rgb": 3}
    tolerance = tolerances.get(name, 0)
    for key, region in cuslide2.items():
        if key.startswith(f"{name}|cuda|"):
            cpu = cuslide2[key.replace("|cuda|", "|cpu|")]
            assert _max_difference(region, cpu) <= tolerance, key


@pytest.mark.parametrize("name", [n for n, file in FILES.items() if file[3]])
def test_cpu_matches_cuslide(pixels, name):
    images, cuslide2, cuslide, _ = pixels
    for key, region in cuslide.items():
        # The plugins differ in how they fill what is outside of the image.
        if key.startswith(f"{name}|") and "border" not in key:
            other = cuslide2[key]
            if key.endswith("batch"):
                region, other = region[:3], other[:3]
            assert _max_difference(region, other) == 0, key


def test_cpu_decoding_is_reported_once(pixels):
    messages = pixels[3]
    for tiles in ("JPEG 2000 tiles", "LZW tiles", "Deflate tiles"):
        assert messages.count(f"{tiles} are decoded on the CPU") == 1


# rocJPEG is asked directly, so that the test does not depend on cuCIM's answer.
_DECODER_SCRIPT = """
import ctypes
from cucim import CuImage

rocjpeg = ctypes.CDLL("librocjpeg.so.1")
handle = ctypes.c_void_p()
print("status:", rocjpeg.rocJpegCreate(0, 0, ctypes.byref(handle)))
"""


def test_jpeg_tiles_are_decoded_on_the_gpu(pixels):
    process = subprocess.run(
        [sys.executable, "-c", _DECODER_SCRIPT],
        capture_output=True,
        text=True,
        timeout=60,
    )
    assert "status:" in process.stdout, process.stderr[-4000:]
    if "status: 0" not in process.stdout:
        pytest.skip("the GPU has no JPEG decoder")
    messages = pixels[3]
    assert "JPEG tiles are decoded on the CPU" not in messages, messages


_ERROR_SCRIPT = """
import sys
from cucim import CuImage

image = CuImage(sys.argv[1])
batch = {"batch_size": 2, "num_workers": 2}
for device in ("cpu", "cuda"):
    for cache in ("nocache", "per_process"):
        CuImage.cache(cache, memory_capacity=64)
        for location, arguments in (((0, 0), {}), ([(0, 0), (9, 9)], batch)):
            try:
                region = image.read_region(
                    location, (64, 64), device=device, **arguments
                )
                if arguments:
                    list(region)
                print("decoded")
            except (RuntimeError, OverflowError) as error:
                print("error:", str(error).replace("\\n", " "))
print("done")
"""


def _overwrite_first_tile(path, offset=None, count=None):
    with tifffile.TiffFile(path, mode="r+") as tif:
        for name, value in (("TileOffsets", offset), ("TileByteCounts", count)):
            if value is not None:
                tag = tif.pages[0].tags[name]
                tag.overwrite([value, *tag.value[1:]])


def _replace_first_tile(path, stream):
    offset = path.stat().st_size
    with open(path, "ab") as file:
        file.write(stream)
    _overwrite_first_tile(path, offset=offset, count=len(stream))


def _encode_lzw(data):
    """Encode without strings: 9-bit codes, and a clear code before each 128."""
    codes = []
    for start in range(0, len(data), 128):
        codes += [256, *data[start : start + 128]]
    bits = "".join(f"{code:09b}" for code in [*codes, 257])
    bits += "0" * (-len(bits) % 8)
    return int(bits, 2).to_bytes(len(bits) // 8, "big")


def _encode_jpeg2000(pixels, **kwargs):
    return imagecodecs.jpeg2k_encode(
        pixels, level=0, mct=False, codecformat="J2K", **kwargs
    )


@pytest.mark.parametrize(
    "case, message",
    [
        ("packbits", "compression 32773 is not supported"),
        ("palette", "a color palette is not supported"),
        ("lzw_outside", "outside the file"),
        ("jpeg_outside", "outside the file"),
        ("jpeg_corrupt", "corrupt"),
        ("jpeg_wrong_size", "JPEG tile 0"),
        ("jpeg2000_wrong_size", "JPEG 2000 tile 0"),
        ("jpeg2000_subsampled", "JPEG 2000 tile 0"),
        ("jpeg2000_12_bit", "JPEG 2000 tile 0"),
        ("lzw_corrupt", "Failed to decode TIFF tile 0"),
        ("lzw_short", "Failed to decode TIFF tile 0"),
        ("deflate_short", "Failed to decode TIFF tile 0"),
        ("lzw_huge_tile", "Tile size exceeds maximum allowed"),
        ("huge_strip", "Raster size exceeds maximum allowed"),
    ],
)
def test_bad_files_raise(tmp_path, case, message):
    path = tmp_path / "x.tif"
    image = _make_image()
    if case == "packbits":
        _tiled(image, path, compression="packbits")
    elif case == "palette":
        colormap = np.zeros((3, 256), np.uint16)
        _tiled(image[..., 0], path, photometric="palette", colormap=colormap)
    elif case == "huge_strip":
        _strips(image, path, compression="lzw")
    elif case.startswith("lzw"):
        _tiled(image, path, compression="lzw")
    elif case.startswith("deflate"):
        _tiled(image, path, compression="adobe_deflate")
    elif case.startswith("jpeg2000"):
        _tiled(image, path, compression=33005)
    else:
        _jpeg(image, path, "444")
    if case.endswith("outside"):
        _overwrite_first_tile(path, offset=2**31)
    elif case == "jpeg_corrupt":
        _overwrite_first_tile(path, count=100)
    elif case == "lzw_corrupt":
        _overwrite_first_tile(path, count=40)
    elif case == "lzw_short":
        # Without the last 64 bytes and the end code. The bytes behind the data
        # must not complete the tile, and zeros would: they are valid codes.
        _replace_first_tile(path, _encode_lzw(bytes(TILE * TILE * 3))[:-74])
    elif case == "deflate_short":
        tile = image[:TILE, :TILE].tobytes()
        _replace_first_tile(path, zlib.compress(tile[:-1]))
    elif case.endswith(("huge_tile", "huge_strip")):
        # 6 GB for a tile, 19 GB for a strip
        tag, value = ("TileWidth", 16_000_000)
        if case == "huge_strip":
            tag, value = ("ImageWidth", 100_000_000)
        with tifffile.TiffFile(path, mode="r+") as tif:
            tif.pages[0].tags[tag].overwrite(value)
    elif case.endswith("wrong_size"):
        if case.startswith("jpeg2000"):
            stream = _encode_jpeg2000(image[:64, :64])
        else:
            stream = _encode_jpeg(image[:64, :64], "444")
        _replace_first_tile(path, stream)
    elif case == "jpeg2000_subsampled":
        # All samples are the zero level, so the coded data is the same for
        # every size of the components. The size is only in the header.
        gray = np.full((TILE, TILE, 3), 128, np.uint8)
        stream = bytearray(_encode_jpeg2000(gray))
        stream[46:48] = stream[49:51] = b"\2\2"
        _replace_first_tile(path, stream)
    elif case == "jpeg2000_12_bit":
        tile = _make_image(dtype=np.uint16)[:TILE, :TILE] >> 4
        _replace_first_tile(path, _encode_jpeg2000(tile, bitspersample=12))

    process = subprocess.run(
        [sys.executable, "-c", _ERROR_SCRIPT, str(path)],
        env=dict(
            os.environ,
            CUCIM_PLUGINS=str(_find_plugin("cuslide2")),
            # glibc then maps new pages for the data of a tile, so zeros follow.
            MALLOC_MMAP_THRESHOLD_="32768",
        ),
        capture_output=True,
        text=True,
        timeout=60,
    )
    assert process.returncode == 0, process.stderr[-4000:]
    lines = [
        line
        for line in process.stdout.splitlines()
        if line.startswith(("error:", "decoded", "done"))
    ]
    assert len(lines) == 9 and lines[-1] == "done", lines
    assert all(message in line for line in lines[:-1]), lines


_THREAD_SCRIPT = """
import sys
from concurrent.futures import ThreadPoolExecutor
import cupy as cp
import numpy as np
from cucim import CuImage

image = CuImage(sys.argv[1])
locations = [(x, y) for y in range(0, 200, 20) for x in range(0, 300, 30)]

def read(location):
    region = image.read_region(location, (90, 80), device="cuda")
    return cp.asnumpy(cp.asarray(region))

expected = [read(location) for location in locations]
with ThreadPoolExecutor(8) as pool:
    results = list(pool.map(read, locations * 5))
for i, region in enumerate(results):
    assert (region == expected[i % len(locations)]).all(), i
print("done")
"""


@pytest.mark.parametrize("compression", ["jpeg", "lzw"])
def test_concurrent_reads(tmp_path, compression):
    path = tmp_path / "x.tif"
    if compression == "jpeg":
        _jpeg(_make_image(), path, "420")
    else:
        _tiled(_make_image(), path, compression=compression)
    process = subprocess.run(
        [sys.executable, "-c", _THREAD_SCRIPT, str(path)],
        env=dict(os.environ, CUCIM_PLUGINS=str(_find_plugin("cuslide2"))),
        capture_output=True,
        text=True,
        timeout=60,
    )
    assert process.returncode == 0, process.stderr[-4000:]
    assert "done" in process.stdout


_SHARED_DECODER_SCRIPT = """
import sys
from concurrent.futures import ThreadPoolExecutor
import cupy as cp
import numpy as np
from cucim import CuImage

images = [CuImage(path) for path in sys.argv[1:]]
reads = [
    (image, (x, y), size)
    for size in (40, 280, 90)
    for x, y in ((0, 0), (20, 10), (130, 5))
    for image in images
]

def read(arguments, device="cuda"):
    image, location, size = arguments
    region = image.read_region(location, (size, size), device=device)
    if device == "cpu":
        return np.asarray(region)
    return cp.asnumpy(cp.asarray(region))

expected = [read(arguments) for arguments in reads]
for i, region in enumerate(expected):
    difference = np.abs(region.astype(int) - read(reads[i], "cpu"))
    assert difference.max() <= 12, (i, difference.max())
with ThreadPoolExecutor(8) as pool:
    results = list(pool.map(read, reads * 5))
for i, region in enumerate(results):
    assert (region == expected[i % len(reads)]).all(), i
print("done")
"""


def test_different_images_share_decoders(tmp_path):
    # Tile sizes, color spaces and tables differ between consecutive reads.
    image = _make_image()
    paths = [str(tmp_path / f"{i}.tif") for i in range(5)]
    _jpeg(image, paths[0], "420")
    _jpeg(image, paths[1], "rgb")
    _jpeg(image, paths[2], "444", shared_tables=True)
    _write_tiff(
        paths[3], np.pad(image, ((0, 212), (0, 92), (0, 0))), 256, "420"
    )
    _write_tiff(paths[4], np.pad(image, ((0, 20), (0, 28), (0, 0))), 64, "444")
    process = subprocess.run(
        [sys.executable, "-c", _SHARED_DECODER_SCRIPT, *paths],
        env=dict(os.environ, CUCIM_PLUGINS=str(_find_plugin("cuslide2"))),
        capture_output=True,
        text=True,
        timeout=60,
    )
    assert process.returncode == 0, process.stderr[-4000:]
    assert "done" in process.stdout


_MEMORY_SCRIPT = """
import sys
from pathlib import Path
import cupy as cp
from cucim import CuImage

path, count, size = sys.argv[1], int(sys.argv[2]), int(sys.argv[3])

def read():
    image = CuImage(path)
    for level in range(image.resolutions["level_count"]):
        if size:
            image.read_region((0, 0), (size, size), level, device="cuda")
        else:
            image.read_region(level=level, device="cuda")
    return image

def used():
    # The kernel driver reports the memory of this process for each of its
    # clients. HIP reports the whole GPU, also what other processes use.
    clients = {}
    for path in Path("/proc/self/fdinfo").iterdir():
        try:
            lines = path.read_text().splitlines()
        except OSError:
            continue
        info = dict(line.split(":", 1) for line in lines if ":" in line)
        if "drm-memory-vram" in info:
            client = info["drm-pdev"], info["drm-client-id"]
            clients[client] = int(info["drm-memory-vram"].split()[0]) * 1024
    if clients:
        return sum(clients.values())
    free, total = cp.cuda.runtime.memGetInfo()
    return total - free

read()
before = used()
images = [read() for _ in range(count)]
assert len(images[0].resolutions["level_dimensions"]) == int(sys.argv[4])
print("MiB for all images:", (used() - before) / 2**20)
"""


def _read_images_and_measure_memory(path, count, size, levels):
    arguments = [str(path), str(count), str(size), str(levels)]
    process = subprocess.run(
        [sys.executable, "-c", _MEMORY_SCRIPT, *arguments],
        env=dict(os.environ, CUCIM_PLUGINS=str(_find_plugin("cuslide2"))),
        capture_output=True,
        text=True,
        timeout=60,
    )
    assert process.returncode == 0, process.stderr[-4000:]
    label, value = process.stdout.strip().splitlines()[-1].split(":")
    assert label == "MiB for all images"
    return float(value)


# The limits leave room for other processes, in case only the memory of the whole
# GPU is known.


def test_open_images_keep_little_gpu_memory(tmp_path):
    # The buffers for 128 tiles of this size take about 190 MiB.
    image = np.zeros((6144, 6144, 3), np.uint8)
    path = _write_tiff(tmp_path / "x.tif", image, 512, "420")
    assert _read_images_and_measure_memory(path, 4, 0, 1) < 256


def test_open_images_keep_no_decoders(tmp_path):
    # A decoder for each level of each image would take about 1 GiB.
    path = tmp_path / "x.tif"
    options = {"tile": (256, 256), "compression": "jpeg", "photometric": "rgb"}
    with tifffile.TiffWriter(path) as tif:
        for level in range(4):
            image = np.zeros((2048 >> level, 2048 >> level, 3), np.uint8)
            tif.write(image, subfiletype=int(level > 0), **options)
    assert _read_images_and_measure_memory(path, 32, 256, 4) < 256
