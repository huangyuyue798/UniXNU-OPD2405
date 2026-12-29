#!/usr/bin/env python3
import os  # added for portable OPD_WORKSPACE/OPD_SERIAL env configuration
"""Reference archive recipe for mainline XNU integration of OpdMali L0/L1.

Mainline placement (NOT run during parallel development):
  copy this file to  unixnu-opd2405/scripts/build-opd-mali.py
  (UniXNU tree.py copies device scripts into <tree>/scripts/ automatically.)

Outputs <tree>/build/opd-mali/libOpdMali.a, which mainline force-loads via
CONFIG_XNU_EXTRA_LD_ARCHIVES in opd2405_defconfig.

Mirrors unixnu-opd2405/scripts/build-mtk-ufs.py make_command() convention.
"""
import argparse
import json
from pathlib import Path
import shutil
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
SOURCES = ["OpdMaliGpueb.cpp", "OpdMaliCore.cpp"]
EXTRA_FLAGS = [
    "-Wall", "-Wextra", "-Werror", "-Wshorten-64-to-32",
    "-Wno-unused-parameter", "-Wno-c99-designator",
    "-Wno-deprecated-volatile", "-Wno-missing-include-dirs",
    "-Wno-missing-designated-field-initializers",
]


def make_command(record: dict, source: Path, destination: Path) -> list:
    command = []
    index = 0
    arguments = record["arguments"]
    while index < len(arguments):
        value = arguments[index]
        if value == record["file"]:
            command.append(str(source))
        elif value == "-o":
            command.extend(["-o", str(destination)])
            index += 1
        elif value in ("-MF", "-MT", "-MQ", "-MJ"):
            index += 1
        elif value in ("-MD", "-MMD", "-MP"):
            pass
        elif value.startswith("-W"):
            pass
        else:
            command.append(value)
        index += 1
    return command


def load_record(record_path: Path) -> dict:
    text = record_path.read_text()
    try:
        return json.loads(text)
    except json.JSONDecodeError:
        obj, _ = json.JSONDecoder().raw_decode(text)
        return obj


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--tree", type=Path, default=None)
    parser.add_argument("--out", type=Path, default=None)
    parser.add_argument("--sources", type=Path, default=None)
    args = parser.parse_args()

    # In <tree>/scripts/build-opd-mali.py, parents[1] == <tree>; fall back to cwd if invoked elsewhere.
    tree = (args.tree or Path.cwd()).resolve()
    out = (args.out or tree / "build/opd-mali").resolve()
    out.mkdir(parents=True, exist_ok=True)

    candidates = [args.sources] if args.sources else []
    candidates += [
        tree / "kits/opd2405/OpdMali/src",   # symlink to unixnu-opd2405/package/OpdMali/src
        ROOT / "package/OpdMali/src",        # if script lives in unixnu-opd2405/scripts/
        tree / "package/OpdMali/src",
        ROOT / "src",                        # if kept under drivers/MaliG615/src
    ]
    source_dir = next((p.resolve() for p in candidates if p and (p / "OpdMaliCore.cpp").is_file()), None)
    if source_dir is None:
        raise SystemExit(f"build-opd-mali: OpdMaliCore.cpp not found (looked in {candidates})")

    record_path = (tree / "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/"
                   "IOPlatformExpert.cpo.json")
    if not record_path.is_file():
        raise SystemExit(f"build-opd-mali: compile record missing: {record_path}")
    record = load_record(record_path)
    if not Path(record["arguments"][0]).exists():
        raise SystemExit("build-opd-mali: kernel compiler missing: " + record["arguments"][0])

    objects = []
    for name in SOURCES:
        source = source_dir / name
        destination = out / (Path(name).stem + ".o")
        command = make_command(record, source, destination)
        command += ["-I", str(source_dir)] + EXTRA_FLAGS
        (out / (Path(name).stem + ".compile-command.json")).write_text(json.dumps(command, indent=2) + "\n")
        log_path = out / (Path(name).stem + ".compile.log")
        proc = subprocess.run(command, cwd=record["directory"], capture_output=True, text=True)
        log_path.write_text(proc.stdout + proc.stderr)
        if proc.returncode != 0 or not destination.is_file() or destination.stat().st_size == 0:
            raise SystemExit(f"build-opd-mali: {name} compile failed:\n{(proc.stdout + proc.stderr)[-4000:]}")
        objects.append(destination)
        print(f"OpdMali: compiled {name}", flush=True)

    archive = out / "libOpdMali.a"
    archive.unlink(missing_ok=True)
    ar = shutil.which("llvm-ar") or "/usr/bin/llvm-ar" or "ar"
    subprocess.run([ar, "rcs", str(archive), *[str(o) for o in objects]], check=True)
    print(f"OpdMali: wrote {archive} ({archive.stat().st_size} bytes, {len(objects)} objects)", flush=True)


if __name__ == "__main__":
    sys.exit(main())
