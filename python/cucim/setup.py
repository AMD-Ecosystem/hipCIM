# SPDX-FileCopyrightText: Copyright (c) 2023-2026, NVIDIA CORPORATION & AFFILIATES. All rights reserved.
# SPDX-License-Identifier: Apache-2.0

from pathlib import Path

from setuptools import setup
from setuptools.dist import Distribution as _Distribution

# Written by `./run build_local` when it builds for AMD GPUs
ROCM_VERSION_FILE = Path(__file__).parent / "src/cucim/clara/rocm_version.txt"


# As we vendor a prebuilt extension module, make sure the distribution is
# treated as impure so the wheel gets a platform tag.
class Distribution(_Distribution):
    def has_ext_modules(self):
        return True

    # rapids-build-backend names the CUDA packages (cucim-cu12, cucim-cu13).
    # The ROCm package gets its name and requirements here.
    def parse_config_files(self, *args, **kwargs):
        super().parse_config_files(*args, **kwargs)
        if not ROCM_VERSION_FILE.is_file():
            return
        major, minor = map(int, ROCM_VERSION_FILE.read_text().split(".")[:2])
        self.metadata.name = f"cucim-rocm-{major}-{minor}"
        self.install_requires = [
            requirement
            for requirement in self.install_requires
            if not requirement.startswith(("cupy-cuda", "nvidia-nvimgcodec"))
        ] + [
            f"cupy-rocm-{major}-{minor}>=14.2.0",
            f"rocm[libraries]>={major}.{minor},<{major}.{minor + 1}",
        ]
        self.metadata.install_requires = self.install_requires


setup(
    distclass=Distribution,
    options={"bdist_wheel": {"py_limited_api": "cp312"}},
)
