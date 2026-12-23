# NVIDIA cuCIM

NVIDIA cuCIM (pronounced "koo-sim", see [here]( https://ipa-reader.com/?text=ku%CB%90%CB%88s%C9%AAm&voice=Joey )) is an open-source, accelerated computer vision and image processing software library for multidimensional images used in biomedical, geospatial, material and life science, and remote sensing use cases.

cuCIM offers:

- Enhanced Image Processing Capabilities for large and n-dimensional tag image file format (TIFF) files
- Accelerated performance through Graphics Processing Unit (GPU)-based image processing and computer vision primitives
- A Straightforward Pythonic Interface with Matching Application Programming Interface (API) for Openslide

cuCIM supports the following formats:

- Aperio ScanScope Virtual Slide (SVS)
- Philips TIFF
- Generic Tiled, Multi-resolution RGB TIFF files with the following compression schemes:
  - No Compression
  - JPEG
  - JPEG2000
  - Lempel-Ziv-Welch (LZW)
  - Deflate

**NOTE:** For the latest stable [README.md](https://github.com/rapidsai/cucim/blob/main/README.md) ensure you are on the `main` branch.

- [GTC 2022 Accelerating Storage IO to GPUs with Magnum IO [S41347]](https://events.rainfocus.com/widget/nvidia/gtcspring2022/sessioncatalog/session/1634960000577001Etxp)
  - cuCIM's GDS API examples: <https://github.com/NVIDIA/MagnumIO/tree/main/gds/readers/cucim-gds>
- [SciPy 2021 cuCIM - A GPU image I/O and processing library](https://www.scipy2021.scipy.org/)
  - [video](https://youtu.be/G46kOOM9xbQ)
- [GTC 2021 cuCIM: A GPU Image I/O and Processing Toolkit [S32194]](https://www.nvidia.com/en-us/on-demand/search/?facet.mimetype[]=event%20session&layout=list&page=1&q=cucim&sort=date)
  - [video](https://www.nvidia.com/en-us/on-demand/session/gtcspring21-s32194/)

**[Developer Page](https://developer.nvidia.com/multidimensional-image-processing)**

**Blogs**
- [Enhanced Image Analysis with Multidimensional Image Processing](https://developer.nvidia.com/blog/enhanced-image-analysis-with-multidimensional-image-processing/)
- [Accelerating Scikit-Image API with cuCIM: n-Dimensional Image Processing and IO on GPUs](https://developer.nvidia.com/blog/cucim-rapid-n-dimensional-image-processing-and-i-o-on-gpus/)
- [Accelerating Digital Pathology Pipelines with NVIDIA Clara™ Deploy](https://developer.nvidia.com/blog/accelerating-digital-pathology-pipelines-with-nvidia-clara-deploy-2/)

**Webinars**

- [cuCIM: a GPU Image IO and Processing Library](https://www.youtube.com/watch?v=G46kOOM9xbQ)

**[Documentation](https://docs.nvidia.com/cucim)**

**Release notes** are available on our [wiki page](https://github.com/rapidsai/cucim/wiki/Release-Notes).

## Install cuCIM

### Conda

#### [Conda (stable)](https://anaconda.org/rapidsai/cucim)

```bash
conda create -n cucim -c rapidsai -c conda-forge cucim cuda-version=`<CUDA version>`
```

`<CUDA version>` should be 12.0+ (e.g., `12.0`, etc.)

#### [Conda (nightlies)](https://anaconda.org/rapidsai-nightly/cucim)

```bash
conda create -n cucim -c rapidsai-nightly -c conda-forge cucim cuda-version=`<CUDA version>`
```

`<CUDA version>` should be 12.0+ (e.g., `12.0`, etc.)

### [PyPI](https://pypi.org/project/cucim/)

Install for CUDA 12:

```bash
pip install cucim-cu12
```

Install for CUDA 13:

```bash
pip install cucim-cu13
```

### AMD GPUs (ROCm)

cuCIM can be built for AMD GPUs with HIP, for Linux on x86_64 with Python 3.12 or later. The package is called `cucim-rocm-10-2`, after the ROCm version it was built with, and is imported as `cucim`. ROCm comes from AMD's Python packages.

1. Uninstall `cucim`, `cucim-cu12`, `cucim-cu13` and `amd-hipcim` if they are present. They install the same `cucim` module, so `cucim-rocm-10-2` cannot share an environment with them. The same applies to CuPy: keep only `cupy-rocm-10-2`.

2. Install CuPy for ROCm, which is not on PyPI, and the ROCm package for your GPU. This is the command for Python 3.12; for 3.13 or 3.14, replace both `cp312` in the URL. Replace `gfx942` with your GPU's target:

   ```bash
   pip install \
     "https://github.com/ROCm/cupy/releases/download/v14.2.0-amd0/cupy_rocm_10_2-14.2.0%2Brocm10.2.amd0-cp312-cp312-manylinux_2_28_x86_64.whl" \
     "rocm[device-gfx942]==10.2.*" \
     --extra-index-url https://stable.repo.amd.com/rocm/whl-next/
   ```

3. [Build the cuCIM wheel](CONTRIBUTING.md#building-for-amd-gpus-rocm) and install it:

   ```bash
   pip install dist/cucim_rocm_10_2-*.whl --extra-index-url https://stable.repo.amd.com/rocm/whl-next/
   ```

**Supported GPUs:** the Linux targets of ROCm 10.2, which are gfx908, gfx90a, gfx942, gfx950, gfx1010 to gfx1012, gfx1030 to gfx1036, gfx1100 to gfx1103, gfx1150 to gfx1153, gfx1200, gfx1201 and gfx1250. With the ROCm package installed, `rocm_agent_enumerator` prints the target of the GPU in your machine. JPEG decoding on the GPU also needs access to the render devices in `/dev/dri`.

**Reading images:**

| Tile compression | `device="cpu"` | `device="cuda"` |
|---|---|---|
| JPEG | CPU (libjpeg-turbo) | GPU (rocJPEG) |
| JPEG 2000, LZW, Deflate, none | CPU | not supported |

- `device="cuda"` selects the AMD GPU; the name is the same as on NVIDIA GPUs.
- The table applies to tiled images with three interleaved 8-bit channels in RGB or YCbCr. Other images, such as grayscale ones, are read on the CPU as RGBA and copied to the GPU for `device="cuda"`.
- Do not use `device="cuda"` for tiles that are not JPEG: it can end the process. Read them with `device="cpu"` and copy the result to the GPU, for example with `cupy.asarray`.
- JPEG tiles that the GPU's decoder does not support, such as progressive JPEG or very small tiles, are decoded on the CPU and then copied to the GPU. cuCIM prints a warning with the reason.
- With ROCm 10.2, `import cucim` sets the environment variable `LIBVA_DRIVER_NAME` to `librocm_sysdeps_gallium` if it is not set and rocJPEG needs it to find its VA-API driver. The variable applies to the whole process and the processes it starts, so other software in them that decodes video through the system's VA-API driver may not find that driver. If you set the variable yourself, cuCIM keeps your value, and with a different driver name reading JPEG tiles with `device="cuda"` raises an error.
- rocJPEG takes its input from host memory, so JPEG tiles are not read with GPUDirect Storage. `cucim.clara.filesystem` uses hipFile, the ROCm counterpart of cuFile.
- This describes the default `cuslide` plugin. The opt-in `cuslide2` plugin also reads other images with `device="cuda"`, see [cuslide2 on AMD GPUs](#cuslide2-on-amd-gpus).

### Notebooks

Please check out our [Welcome](notebooks/Welcome.ipynb) notebook ([NBViewer](https://nbviewer.org/github/rapidsai/cucim/blob/main/notebooks/Welcome.ipynb))

#### Downloading sample images

To download images used in the notebooks, please execute the following commands from the repository root folder to copy sample input images into `notebooks/input` folder:

(You will need [Docker](https://www.docker.com/) installed in your system)

```bash
./run download_testdata
```
or

```bash
mkdir -p notebooks/input
tmp_id=$(docker create gigony/svs-testdata:little-big)
docker cp $tmp_id:/input notebooks
docker rm -v ${tmp_id}
```

## cuslide2 Plugin

> **Note:** `cuslide` is still the default plugin. `cuslide2` is opt-in (see below)
> and is included in the pip wheels and in the conda packages (`libcucim`). It uses
> [nvImageCodec](https://developer.nvidia.com/nvimagecodec) for GPU-accelerated
> TIFF decoding and adds tile-level caching, async batch decoding, and broader
> format support. The original `cuslide` plugin is planned to be deprecated in favor
> of `cuslide2`, so please plan to migrate existing workflows to `cuslide2`.

### Enabling cuslide2

To enable the cuslide2 plugin, set the `ENABLE_CUSLIDE2` environment variable:

```bash
ENABLE_CUSLIDE2=1 python your_script.py
```

### Requirements

The plugin decodes with [nvImageCodec](https://developer.nvidia.com/nvimagecodec)
(`>=0.10.0,<0.11.0`) and needs its nvJPEG2000 and nvTIFF libraries to read JPEG 2000
and TIFF files, in addition to nvJPEG for JPEG.

- **pip:** `pip install cucim-cu13` (or `cucim-cu12`) installs
  `nvidia-nvimgcodec-cu13[nvjpeg,nvjpeg2k,nvtiff]` (`-cu12` for CUDA 12). The plugin
  finds the nvImageCodec library in the `nvidia/nvimgcodec` directory of
  `site-packages`, and `LD_LIBRARY_PATH` does not have to be set. If you
  installed `nvidia-nvimgcodec-cu13` without these extras, install them with
  `pip install "nvidia-nvimgcodec-cu13[nvjpeg,nvjpeg2k,nvtiff]"`. Without them,
  nvImageCodec prints `Failed to load nvtiff library!` or
  `Failed to load nvjpeg2k library!`, and cuslide2 reports the wrong number of
  levels and tile sizes of `(0, 0)` or fails to read JPEG 2000 files.

- **Conda:** The `libcucim` package includes cuslide2 and depends on the
  nvImageCodec and codec libraries. The plugin loads them from the active
  Conda environment's `lib` directory without setting `LD_LIBRARY_PATH`.

### cuslide2 on AMD GPUs

ROCm has no counterpart of nvImageCodec. In a [ROCm build](#amd-gpus-rocm), cuslide2 reads the TIFF structure with libtiff and decodes with rocJPEG and the CPU codecs of the `cuslide` plugin. It needs no further packages and is enabled in the same way.

| Compression | `device="cpu"` | `device="cuda"` |
|---|---|---|
| JPEG tiles with three interleaved channels | CPU (libjpeg-turbo) | GPU (rocJPEG) |
| Other JPEG tiles, JPEG strips | CPU (libjpeg-turbo) | CPU, then copied to the GPU |
| JPEG 2000 (33003, 33005, 34712) | CPU (OpenJPEG) | CPU, then copied to the GPU |
| LZW, Deflate, none | CPU | CPU, then copied to the GPU |

- On NVIDIA GPUs, nvImageCodec can decode JPEG 2000, LZW and Deflate on the GPU. Here these are CPU-decoded, so expect the speed of the CPU. cuCIM prints a warning once for each kind of image that is decoded on the CPU for `device="cuda"`.
- JPEG tiles that the GPU's decoder does not support are decoded on the CPU, as in the `cuslide` plugin.
- Images can have tiles or strips and 8 or 16 bits per sample. JPEG 2000 needs three interleaved 8-bit channels. Color palettes and other compression schemes, such as PackBits, WebP and Zstandard, raise an error.
- Open images keep no GPU memory for decoding. The process keeps the JPEG decoders for later reads of any image, one for each read that ran at the same time. An idle decoder has about 8 MB of GPU memory and buffers of up to 16 MB. Larger buffers, which reads of many tiles need, are freed after the read.
- `CUCIM_MAX_DECODER_THREADS` limits the CPU threads that decode the tiles of one region, or of one group of up to 64 patches of a batch. Several groups can be decoded at the same time, each with its own threads. The default is a quarter of the hardware threads, but at most 8. Some tiles are always decoded one after another: those of a single region when a cache is enabled, and JPEG tiles that the GPU's decoder does not support.

### Test Scripts

The test scripts are in the cuCIM repository (`scripts/`) and are not installed
with the packages. They use the cuslide2 plugin of a source build in the checkout
if there is one, and the plugin of the installed package otherwise.
They fail if the tile sizes of the image are `(0, 0)` or if all decoded tiles are zero.

cuCIM provides test scripts to verify cuslide2 functionality with different TIFF formats:

**Aperio SVS files:**

```bash
# Download a sample SVS file and run the test
python scripts/test_aperio_svs.py --download

# Or test with your own SVS file
ENABLE_CUSLIDE2=1 python scripts/test_aperio_svs.py /path/to/your/file.svs
```

**Philips TIFF files:**

```bash
# Test with a Philips TIFF file
ENABLE_CUSLIDE2=1 python scripts/test_philips_tiff.py /path/to/your/philips.tiff

# List available test options
python scripts/test_philips_tiff.py --help
```

## Build/Install from Source

See build [instructions](CONTRIBUTING.md#setting-up-your-build-environment).

## Contributing Guide

Contributions to cuCIM are more than welcome!
Please review the [CONTRIBUTING.md](https://github.com/rapidsai/cucim/blob/main/CONTRIBUTING.md) file for information on how to contribute code and issues to the project.

## Acknowledgments

Without awesome third-party open source software, this project wouldn't exist.

Please find [LICENSE-3rdparty.md](LICENSE-3rdparty.md) to see which third-party open source software
is used in this project.

## License

Apache-2.0 License (see [LICENSE](LICENSE) file).

Copyright (c) 2020-2026, NVIDIA CORPORATION.
