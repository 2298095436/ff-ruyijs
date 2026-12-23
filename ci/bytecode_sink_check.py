"""Exercise the shared binary writer without building SpiderMonkey."""

import os
from pathlib import Path
import subprocess
import tempfile


def main():
    root = Path(__file__).resolve().parents[1]
    with tempfile.TemporaryDirectory() as temp:
        binary = Path(temp) / "bytecode-sink"
        subprocess.run([os.environ.get("CXX", "c++"), "-std=c++20", "-pthread", "-O2",
                        "-Wall", "-Wextra", "-Werror", "-DRUYIJS_KEYPATH", "-Isrc", "-Inative",
                        "ci/bytecode_sink_test.cpp", "src/runtime/keypath_config.cpp", "-o", binary],
                       cwd=root, check=True, timeout=90)
        env = {k: v for k, v in os.environ.items() if not k.startswith("RUYIJS_BYTECODE_")}
        subprocess.run([binary, temp], env=env, check=True, timeout=15)
    print("Bytecode writer ordering, wraparound, no-clobber, producer loss and budget passed")


if __name__ == "__main__":
    main()
