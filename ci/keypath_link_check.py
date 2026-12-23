"""Check that only the opt-in Linux shell links the probes."""
from pathlib import Path
import shlex
import subprocess


ROOT = Path(__file__).resolve().parents[1]


def objects(target, build="build/linux"):
    lines = subprocess.check_output(
        ["ninja", "-C", build, "-t", "commands", target],
        cwd=ROOT, timeout=30, text=True).splitlines()
    units = [arg for arg in shlex.split(lines[-1])
             if arg.startswith("CMakeFiles/") and arg.endswith(".o")]
    assert units and len(set(units)) == len(units), target
    return set(units)


def main():
    stock = objects("js")
    traced = objects("js-keypath")
    assert all(unit.startswith("CMakeFiles/ruyijs_objects.dir/") and "keypath" not in unit
               for unit in stock)
    for executable, expected in (("js", False), ("js-keypath", True)):
        with (ROOT / "dist" / executable).open("rb") as shell:
            assert (b"RUYIJS_KEYPATH_TRACE" in shell.read()) == expected, executable
    engine = {unit for unit in traced if unit.startswith("CMakeFiles/keypath_engine.dir/")}
    recorder = {unit for unit in traced if "/src/runtime/keypath" in unit}
    assert engine and len(recorder) == 3
    replacements = traced - stock - engine - recorder
    paired = {unit.replace("keypath_objects.dir/", "ruyijs_objects.dir/").replace(
        "generated/keypath/callbacks.cpp", "src/execution_scheduling/callbacks.cpp")
        for unit in replacements}
    assert paired == stock - traced, paired.symmetric_difference(stock - traced)
    # A new probe whose owner was missed by CMake would otherwise silently
    # get the stock implementation in both executables.
    for unit in stock & traced:
        source = ROOT / unit.split("ruyijs_objects.dir/")[1][:-2]
        if source.is_file():
            assert "RUYIJS_KEYPATH" not in source.read_text(encoding="utf-8"), source
    print(f"Stock shell has {len(stock)} native objects and no keypath probes. "
          f"Trace shell replaces {len(paired)} objects and adds {len(engine)} engine units.")


if __name__ == "__main__":
    main()
