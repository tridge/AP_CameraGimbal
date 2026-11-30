#!/usr/bin/env python3
"""Fetch the pinned RV1106 build-time Rockit ABI. The camera supplies librockit.so."""

import argparse
import hashlib
import os
from pathlib import Path
import tempfile
from urllib.request import urlopen

BASE = ("https://raw.githubusercontent.com/LuckfoxTECH/luckfox-pico/"
        "824b817f889c2cbff1d48fcdb18ab494a68f69d1/media/rockit/rockit/")
FILES = {
    "mpi/sdk/include/rk_comm_mb.h": "7ba6b839615f7c62340562d93db2d01e2cf5d3e47f90d6f7b68e0b685a4ddd39",
    "mpi/sdk/include/rk_comm_rc.h": "3f22d0e5a9b01d2ef54d4066d1d3d4e767883c8ffc4cb510ecde5e9d88ff217b",
    "mpi/sdk/include/rk_comm_sys.h": "3a2805d42d0d8d8f8110c5487f2c03c5680a47babd8348c4d6b6b3cda86a867c",
    "mpi/sdk/include/rk_comm_venc.h": "ccf46c45c23e139580f3bfcfc7ec09ee2b89d5d9f30e49137bdf87a056b0955e",
    "mpi/sdk/include/rk_comm_video.h": "598e41f9996d0843422e553aa6973adc39ae578cb25d95052fbde75974760e3d",
    "mpi/sdk/include/rk_common.h": "ef3da84bf65e727de587be7665f29dbdb135326549736dbed0c1366d53e2b418",
    "mpi/sdk/include/rk_debug.h": "0eafe476c5f18d5b79cf4195b79bbf03b838e97c967dfa9f10749d98c972cbfc",
    "mpi/sdk/include/rk_defines.h": "5221bb841b6889f1f4921d3e3dba7685473d4b2f11baa12321d408a8c16c131e",
    "mpi/sdk/include/rk_errno.h": "6b5dedbbbaae6f1a3da0c1c9b7ba8c63b1491a12a4219033a72d784001178137",
    "mpi/sdk/include/rk_mpi_mb.h": "0c54ef75e4904096165e6229469e75bb981ebb535ee8cd1699b6bb27857375cf",
    "mpi/sdk/include/rk_mpi_sys.h": "0b7d08b59d437acfb2bbbdabfbb39b77631b34cd904b2ebd041ba34c98fcbac9",
    "mpi/sdk/include/rk_mpi_venc.h": "7f7c1e3ee3806294d1b375e7e0751d53f538538e8ccd41a7ee1a609c738c9ddd",
    "mpi/sdk/include/rk_type.h": "1ca5eabff89c39034a5be31185a13709da0f697f3f9cac7637e41ea59bed924f",
    "lib/lib32/librockit.so": "3f92f8c41ffe9ad72e407b68750906fcff89ea06758f14a3fc2a3d87061e3d0f",
}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("destination", type=Path)
    root = parser.parse_args().destination
    for name, digest in FILES.items():
        dest = root / name
        if dest.is_file() and hashlib.sha256(dest.read_bytes()).hexdigest() == digest:
            continue
        with urlopen(BASE + name, timeout=30) as response:
            data = response.read()
        if hashlib.sha256(data).hexdigest() != digest:
            raise ValueError(f"checksum mismatch for {name}")
        dest.parent.mkdir(parents=True, exist_ok=True)
        with tempfile.NamedTemporaryFile(dir=dest.parent, delete=False) as temp:
            temp.write(data)
        os.replace(temp.name, dest)


if __name__ == "__main__":
    main()
