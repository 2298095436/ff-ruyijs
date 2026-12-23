"""Build and run the Linux recorder tests without a Firefox checkout."""
import os
from pathlib import Path
import subprocess
import tempfile


def main():
    root = Path(__file__).resolve().parents[1]
    with tempfile.TemporaryDirectory() as temp:
        binary = Path(temp) / "sink"
        subprocess.run([os.environ.get("CXX", "c++"), "-std=c++20", "-pthread", "-O2",
                        "-Wall", "-Wextra", "-Werror", "-DRUYIJS_KEYPATH", "-Isrc",
                        "ci/keypath_sink_test.cpp", "src/runtime/keypath_config.cpp",
                        "src/runtime/keypath_sink.cpp", "-o", binary], cwd=root,
                       check=True, timeout=90)
        env = {k: v for k, v in os.environ.items() if not k.startswith("RUYIJS_KEYPATH_")}
        subprocess.run([binary, temp], env=env, check=True, timeout=15)
    print("Keypath config, concurrency, redaction, limits and shutdown passed")


if __name__ == "__main__":
    main()
