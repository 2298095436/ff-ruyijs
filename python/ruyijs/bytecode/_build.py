"""Build the offline library in a wheel or a private source-checkout cache."""

import hashlib
import os
from pathlib import Path
import platform
import shlex
import shutil
import subprocess
import sys
import tempfile


LIBRARY = "_ruyibc.so"


def compile_library(root, target, *, wheel=False):
    compiler = os.environ.get("CXX") or shutil.which("clang++") or "c++"
    flags = ["-std=c++20", "-O3", "-fPIC", "-pthread", "-fvisibility=hidden", "-fvisibility-inlines-hidden",
             "-dynamiclib" if sys.platform == "darwin" else "-shared"]
    if wheel and sys.platform == "linux":
        flags += ["-static-libstdc++", "-static-libgcc", "-Wl,--exclude-libs,ALL"]
    subprocess.run([*shlex.split(compiler), *flags, root / "native/bytecode/offline/api.cpp",
                    "-o", target], check=True)


def library_path():
    override = os.environ.get("RUYIJS_BYTECODE_LIBRARY")
    if override:
        return Path(override).resolve(strict=True)
    package = Path(__file__).resolve().parent
    bundled = package / LIBRARY
    if bundled.is_file():
        return bundled
    root = package.parents[2]
    source = root / "native/bytecode/offline"
    if not (source / "api.cpp").is_file() or sys.platform not in ("linux", "darwin"):
        raise OSError("offline library missing, install a Linux bytecode wheel or run from source")
    digest = hashlib.sha256()
    for path in [source.parent / "format.h", *sorted(source.glob("*.h")), source / "api.cpp",
                 Path(__file__)]:
        digest.update(path.read_bytes())
    cache = Path(os.environ.get("XDG_CACHE_HOME") or Path.home() / ".cache") / "ruyijs-bytecode"
    cache.mkdir(mode=0o700, parents=True, exist_ok=True)
    st = cache.lstat()
    if cache.is_symlink() or st.st_uid != os.getuid() or st.st_mode & 0o022:
        raise OSError(f"expected a private build cache at {cache}")
    target = cache / f"{sys.platform}-{platform.machine()}-{digest.hexdigest()[:24]}.so"
    if not target.is_file():
        with tempfile.TemporaryDirectory(dir=cache) as tmp:
            binary = Path(tmp) / LIBRARY
            try:
                compile_library(root, binary)
            except (subprocess.CalledProcessError, FileNotFoundError) as exc:
                raise OSError("building the offline library requires a C++20 compiler (CXX)") from exc
            os.replace(binary, target)
    return target
