"""Check Linux link isolation between stock, JSONL and bytecode shells."""

import argparse
from pathlib import Path

from keypath_link_check import ROOT, objects


def check(build, control, dist):
    traced = objects("js-bytecode", build)
    for executable in ("js", "js-keypath"):
        assert not any("/bytecode/" in unit for unit in objects(executable, control))
        assert b"RUYIJS_BYTECODE_TRACE" not in (dist / executable).read_bytes()
    shell = (build / "dist/js-bytecode").read_bytes()
    assert b"RUYIJS_BYTECODE_TRACE" in shell and b"RUYIJS_KEYPATH_TRACE" in shell
    assert not (build / "dist/js").exists()
    assert not (build / "dist/js-keypath").exists()
    engine = {u for u in traced if "keypath_engine.dir/" in u}
    assert engine and all("/generated/bytecode/" in u for u in engine)
    assert any(u.endswith("/Interpreter.cpp.o") for u in engine)
    recorder = {Path(u).name for u in traced if "/native/bytecode/" in u}
    assert recorder == {"recorder.cpp.o", "sink.cpp.o"}
    common = {u for u in traced if "ruyijs_objects.dir/" in u}
    for unit in common:
        source = ROOT / unit.split("ruyijs_objects.dir/")[1][:-2]
        if source.is_file():
            assert "RUYIJS_BYTECODE" not in source.read_text(encoding="utf-8"), source
    print(f"js-bytecode links {len(engine)} engine units, {len(recorder)} recorder units "
          f"and {len(common)} uninstrumented common objects. Both control binaries are isolated.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build", type=Path, default=ROOT / "build/bytecode-linux")
    parser.add_argument("--control", type=Path, default=ROOT / "build/linux")
    parser.add_argument("--dist", type=Path, default=ROOT / "dist")
    args = parser.parse_args()
    check(args.build, args.control, args.dist)
