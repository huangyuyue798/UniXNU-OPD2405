#!/usr/bin/env python3
import os  # added for portable OPD_WORKSPACE/OPD_SERIAL env configuration
"""Build L2 static library libOpdMaliL2.a via single-file -c compiles only.

Never links kernel.macho, never runs full kernel build scripts, never touches files
outside drivers/MaliG615/L2_work/. Can be invoked from Windows host (delegates to
docker exec opd2405-build) or directly inside the container.
"""
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys

SOURCES = ["OpdMaliL2.cpp", "OpdMaliUapiStub.cpp"]
EXTRA_FLAGS = [
    "-Wall", "-Wextra", "-Werror", "-Wshorten-64-to-32",
    "-Wno-unused-parameter", "-Wno-c99-designator",
    "-Wno-deprecated-volatile", "-Wno-missing-include-dirs",
    "-Wno-missing-designated-field-initializers",
]


def make_command(record: dict, source: Path, destination: Path, src_dirs: list) -> list:
    raw = record["arguments"]
    cmd = []
    i = 0
    while i < len(raw):
        value = raw[i]
        if value == record["file"]:
            cmd.append(str(source))
            i += 1
        elif value == "-o":
            cmd.extend(["-o", str(destination)])
            i += 2
        elif value in ("-MF", "-MT", "-MQ", "-MJ"):
            i += 2
        elif value in ("-MD", "-MMD", "-MP"):
            i += 1
        elif value.startswith("-W"):
            i += 1
        else:
            cmd.append(value)
            i += 1
    cmd = [a for a in cmd if a != "-c"] + ["-c"]
    for d in src_dirs:
        cmd += ["-I" + str(d)]
    return cmd + EXTRA_FLAGS


def run_inside_container() -> int:
    l2_base = Path(__file__).resolve().parent
    l1_src = Path("/work/drivers/MaliG615/src")
    l2_src = l2_base / "src"
    out = l2_base / "build"
    tmp = l2_base / "tmp"
    out.mkdir(parents=True, exist_ok=True)
    tmp.mkdir(parents=True, exist_ok=True)

    cpo = Path(
        "/work/repos/UniXNU-main/out/opd2405/macos-27.3-26C5035r/opd2405/tree/"
        "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json"
    )
    record, _ = json.JSONDecoder().raw_decode(cpo.read_text())

    objects = []
    summary = {}
    for name in SOURCES:
        src = l2_src / name
        obj = out / (Path(name).stem + ".o")
        log = out / (Path(name).stem + ".compile.log")
        cmd = make_command(record, src, obj, [l1_src, l2_src])
        (out / (Path(name).stem + ".args.json")).write_text(
            json.dumps({"cwd": record["directory"], "command": cmd}, indent=2) + "\n"
        )
        env = dict(os.environ)
        env["TMPDIR"] = str(tmp)
        proc = subprocess.run(cmd, cwd=record["directory"], env=env, capture_output=True, text=True)
        log.write_text(f"exit_code: {proc.returncode}\n--- STDOUT ---\n{proc.stdout}\n--- STDERR ---\n{proc.stderr}\n")

        nm_tool = "/usr/bin/llvm-nm" if Path("/usr/bin/llvm-nm").exists() else (shutil.which("llvm-nm") or "nm")
        undef = []
        defined = []
        if proc.returncode == 0 and obj.exists():
            up = subprocess.run([nm_tool, "-u", str(obj)], capture_output=True, text=True)
            undef = sorted({l.strip() for l in up.stdout.splitlines() if l.strip()})
            dp = subprocess.run([nm_tool, "--defined-only", str(obj)], capture_output=True, text=True)
            defined = sorted({l.strip().split()[-1] for l in dp.stdout.splitlines() if l.strip() and len(l.split()) >= 3})

        summary[name] = {
            "exit_code": proc.returncode,
            "obj_size": obj.stat().st_size if obj.exists() else 0,
            "stderr_tail": proc.stderr[-4000:],
            "undefined": undef,
            "defined": defined,
        }
        print(f"[compile] {name}: rc={proc.returncode} size={summary[name]['obj_size']} undef={len(undef)}", flush=True)
        if proc.returncode != 0:
            print(proc.stderr[-6000:], flush=True)
            (out / "compile_summary.json").write_text(json.dumps(summary, indent=2) + "\n")
            return 1
        objects.append(obj)

    ar = "/usr/bin/llvm-ar" if Path("/usr/bin/llvm-ar").exists() else (shutil.which("llvm-ar") or "ar")
    nm_tool = "/usr/bin/llvm-nm" if Path("/usr/bin/llvm-nm").exists() else (shutil.which("llvm-nm") or "nm")
    archive = out / "libOpdMaliL2.a"
    archive.unlink(missing_ok=True)
    ar_p = subprocess.run([ar, "rcs", str(archive), *[str(o) for o in objects]], capture_output=True, text=True)

    all_undef, all_defined = set(), set()
    for o in objects:
        up = subprocess.run([nm_tool, "-u", str(o)], capture_output=True, text=True)
        all_undef.update(l.strip() for l in up.stdout.splitlines() if l.strip())
        dp = subprocess.run([nm_tool, "--defined-only", str(o)], capture_output=True, text=True)
        for line in dp.stdout.splitlines():
            parts = line.split()
            if len(parts) >= 3:
                all_defined.add(parts[-1])

    l1_archive = Path("/work/drivers/MaliG615/build_check/libOpdMali.a")
    l1_defined = set()
    if l1_archive.exists():
        lp = subprocess.run([nm_tool, "--defined-only", str(l1_archive)], capture_output=True, text=True)
        for line in lp.stdout.splitlines():
            parts = line.split()
            if len(parts) >= 3 and parts[-2] in ("T", "S", "D", "B", "t"):
                l1_defined.add(parts[-1])

    mod_init = sorted(s for s in all_defined if "mod_init" in s or "__GLOBAL__sub_I_" in s)
    l1_externs = sorted(s for s in all_undef if "opd_mali_diag_" in s)
    missing_l1 = [s for s in l1_externs if s not in l1_defined]

    summary["_archive"] = {
        "path": str(archive),
        "exists": archive.exists(),
        "size": archive.stat().st_size if archive.exists() else 0,
        "ar_rc": ar_p.returncode,
        "all_undefined": sorted(all_undef),
        "exported_l2_c_symbols": sorted(s for s in all_defined if s.startswith("_opd_mali_")),
        "l1_extern_dependencies": l1_externs,
        "l1_externs_verified_in_libOpdMali": l1_externs and not missing_l1,
        "missing_l1_symbols": missing_l1,
        "mod_init_symbols": mod_init,
    }
    (out / "compile_summary.json").write_text(json.dumps(summary["_archive"], indent=2) + "\n")
    print(json.dumps(summary["_archive"], indent=2), flush=True)

    ok = (
        ar_p.returncode == 0 and archive.exists() and archive.stat().st_size > 0
        and not missing_l1 and not mod_init
    )
    return 0 if ok else 1


def main() -> int:
    if os.path.isdir("/work/drivers/MaliG615/src") and Path("/work").exists():
        return run_inside_container()

    # Windows host path: delegate to container opd2405-build via docker exec.
    env = dict(os.environ)
    env["MSYS_NO_PATHCONV"] = "1"
    env["MSYS2_ARG_CONV_EXCL"] = "*"
    subprocess.run(["docker", "start", "opd2405-build"], check=True, capture_output=True)
    p = subprocess.run(
        ["docker", "exec", "-e", "MSYS_NO_PATHCONV=1", "opd2405-build",
         "python3", "/work/drivers/MaliG615/L2_work/build_l2.py"],
        env=env,
    )
    return p.returncode


if __name__ == "__main__":
    sys.exit(main())
