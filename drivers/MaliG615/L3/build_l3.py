#!/usr/bin/env python3
import os  # added for portable OPD_WORKSPACE/OPD_SERIAL env configuration
"""Build L3 static library libOpdMaliL3.a via single-file -c compiles + ar only.

Modeled on L2_work/build_l2.py (filters -MF/-MD etc.). Never links kernel.macho,
never runs kernel prelink/rebuild scripts, writes ONLY inside L3_work/.
Can run from Windows host (delegates to docker exec opd2405-build) or inside container.
Also verifies external symbol closure against libOpdMali.a + libOpdMaliL2.a and
computes Mach-O __DATA non-zero / __bss+common / __TEXT,cstring section totals.
"""
import json
import os
from pathlib import Path
import struct
import subprocess
import sys

SOURCES = ["OpdMaliL3.cpp"]
EXTRA_FLAGS = [
    "-Wall", "-Wextra", "-Werror", "-Wshorten-64-to-32",
    "-Wno-unused-parameter", "-Wno-c99-designator",
    "-Wno-deprecated-volatile", "-Wno-missing-include-dirs",
    "-Wno-missing-designated-field-initializers",
]
# Well-known XNU kernel symbols / IOKit C++ symbols expected to be resolved by kernel prelink.
ALLOWED_KERNEL_SYMBOLS = {
    "_printf", "_IODelay",
    "__ZN18IOMemoryDescriptor19withPhysicalAddressEyyj",  # checked dynamically via l1/l2 undef too
}


def macho_section_totals(obj_path: Path) -> dict:
    data = obj_path.read_bytes()
    magic = struct.unpack_from("<I", data, 0)[0]
    if magic != 0xFEEDFACF:
        return {"error": "not a 64-bit little-endian Mach-O object"}
    ncmds, sizeofcmds = struct.unpack_from("<II", data, 16)
    off = 32
    totals = {
        "data_nonzero_bytes": 0,          # __DATA/__DATA_CONST non-zerofill (excl. bss/common)
        "data_seg_only_nonzero_bytes": 0, # __DATA segment only, non-zerofill
        "bss_common_bytes": 0,           # zerofill sections (__bss/__common/etc.)
        "cstring_bytes": 0,              # __TEXT,__cstring
        "text_code_bytes": 0,            # __TEXT,__text
        "mod_init_bytes": 0,             # __DATA,__mod_init_func (must be 0)
        "sections": {},
    }
    for _ in range(ncmds):
        cmd, cmdsize = struct.unpack_from("<II", data, off)
        if cmd == 0x19:  # LC_SEGMENT_64
            segname_raw = data[off + 8:off + 24].split(b"\0", 1)[0].decode("ascii", "replace")
            nsects = struct.unpack_from("<I", data, off + 64)[0]
            soff = off + 72
            for s in range(nsects):
                sec = data[soff + s * 80: soff + (s + 1) * 80]
                sectname = sec[0:16].split(b"\0", 1)[0].decode("ascii", "replace")
                segname = sec[16:32].split(b"\0", 1)[0].decode("ascii", "replace")
                size = struct.unpack_from("<Q", sec, 40)[0]
                flags = struct.unpack_from("<I", sec, 64)[0]
                s_type = flags & 0xFF
                key = f"{segname},{sectname}"
                totals["sections"][key] = totals["sections"].get(key, 0) + size
                is_zerofill = (s_type == 0x1) or sectname in ("__bss", "__common") or segname == "__BSS"
                if is_zerofill:
                    totals["bss_common_bytes"] += size
                elif segname in ("__DATA", "__DATA_CONST"):
                    totals["data_nonzero_bytes"] += size
                    if segname == "__DATA":
                        totals["data_seg_only_nonzero_bytes"] += size
                    if sectname == "__mod_init_func":
                        totals["mod_init_bytes"] += size
                if sectname == "__cstring":
                    totals["cstring_bytes"] += size
                if segname == "__TEXT" and sectname == "__text":
                    totals["text_code_bytes"] += size
        off += cmdsize
    totals.pop("error", None)
    return totals


def archive_defined_symbols(archive: Path, nm_tool: str) -> set:
    defined = set()
    if not archive.exists():
        return defined
    p = subprocess.run([nm_tool, "--defined-only", str(archive)], capture_output=True, text=True)
    for line in p.stdout.splitlines():
        parts = line.split()
        if len(parts) >= 3 and parts[-2] in ("T", "S", "D", "B", "t", "s", "b"):
            defined.add(parts[-1])
    return defined


def run_inside_container() -> int:
    l3_base = Path(__file__).resolve().parent
    l1_src = Path("/work/drivers/MaliG615/src")
    l2_src = Path("/work/drivers/MaliG615/L2_work/src")
    l3_src = l3_base / "src"
    out = l3_base / "build"
    tmp = l3_base / "tmp"
    out.mkdir(parents=True, exist_ok=True)
    tmp.mkdir(parents=True, exist_ok=True)

    cpo = Path(
        "/work/repos/UniXNU-main/out/opd2405/macos-27.3-26C5035r/opd2405/tree/"
        "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json"
    )
    record, _ = json.JSONDecoder().raw_decode(cpo.read_text())

    nm_tool = "/usr/bin/llvm-nm" if Path("/usr/bin/llvm-nm").exists() else "llvm-nm"
    ar = "/usr/bin/llvm-ar" if Path("/usr/bin/llvm-ar").exists() else "llvm-ar"

    objects = []
    compile_summary = {}
    section_totals = {
        "data_nonzero_bytes": 0,
        "data_seg_only_nonzero_bytes": 0,
        "bss_common_bytes": 0,
        "cstring_bytes": 0,
        "text_code_bytes": 0,
        "mod_init_bytes": 0,
    }

    for name in SOURCES:
        src = l3_src / name
        obj = out / (Path(name).stem + ".o")
        log = out / (Path(name).stem + ".compile.log")
        # Filter args exactly like L2 build, adding L1, L2 and L3 include paths.
        cmd = []
        raw = record["arguments"]
        i = 0
        while i < len(raw):
            value = raw[i]
            if value == record["file"]:
                cmd.append(str(src))
                i += 1
            elif value == "-o":
                cmd.extend(["-o", str(obj)])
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
        for d in (l2_src, l1_src, l3_src):
            cmd += ["-I" + str(d)]
        cmd += EXTRA_FLAGS

        (out / (Path(name).stem + ".args.json")).write_text(
            json.dumps({"cwd": record["directory"], "command": cmd}, indent=2) + "\n"
        )
        env = dict(os.environ)
        env["TMPDIR"] = str(tmp)
        proc = subprocess.run(cmd, cwd=record["directory"], env=env, capture_output=True, text=True)
        log.write_text(f"exit_code: {proc.returncode}\n--- STDOUT ---\n{proc.stdout}\n--- STDERR ---\n{proc.stderr}\n")
        compile_summary[name] = {
            "exit_code": proc.returncode,
            "stderr_tail": proc.stderr[-4000:],
        }
        print(f"[compile] {name}: rc={proc.returncode}", flush=True)
        if proc.returncode != 0:
            print(proc.stderr[-8000:], flush=True)
            (out / "compile_summary.json").write_text(json.dumps(compile_summary, indent=2) + "\n")
            return 1
        objects.append(obj)
        st = macho_section_totals(obj)
        for k in section_totals:
            section_totals[k] += st.get(k, 0)
        compile_summary[name]["macho_sections"] = st

    archive = out / "libOpdMaliL3.a"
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

    l1_defined = archive_defined_symbols(Path("/work/drivers/MaliG615/build_check/libOpdMali.a"), nm_tool)
    l2_archive = Path("/work/drivers/MaliG615/L2_work/build/libOpdMaliL2.a")
    l2_defined = archive_defined_symbols(l2_archive, nm_tool)

    # Collect undefined symbols referenced by L1+L2 that kernel prelink resolves (IOKit C++, etc.)
    l2_undef = set()
    l2_up = subprocess.run([nm_tool, "-u", str(l2_archive)], capture_output=True, text=True)
    for line in l2_up.stdout.splitlines():
        s = line.strip()
        if s:
            l2_undef.add(s)

    l3_self_undef = sorted(all_undef - all_defined)
    missing_from_l1_l2 = sorted(
        s for s in l3_self_undef if s not in l1_defined and s not in l2_defined
    )
    # Everything not in L1/L2 must be a symbol L2 itself imports from XNU kernel prelink
    # (or an explicitly allowed kernel symbol).
    non_l2_undef = sorted(s for s in missing_from_l1_l2 if s not in l2_undef and s not in ALLOWED_KERNEL_SYMBOLS)
    mod_init = sorted(s for s in all_defined if "mod_init" in s or "__GLOBAL__sub_I_" in s)
    l3_c_exports = sorted(s for s in all_defined if s.startswith("_opd_mali_l3_"))

    section_check = {
        "data_nonzero_bytes": section_totals["data_nonzero_bytes"],
        "data_seg_only_nonzero_bytes": section_totals["data_seg_only_nonzero_bytes"],
        "bss_common_bytes": section_totals["bss_common_bytes"],
        "cstring_bytes": section_totals["cstring_bytes"],
        "text_code_bytes": section_totals["text_code_bytes"],
        "mod_init_bytes": section_totals["mod_init_bytes"],
        "limits_ok": (
            section_totals["data_nonzero_bytes"] < 8192
            and section_totals["bss_common_bytes"] < 32768
            and section_totals["cstring_bytes"] < 16384
            and section_totals["mod_init_bytes"] == 0
        ),
    }

    summary = {
        "archive": str(archive),
        "archive_size_bytes": archive.stat().st_size if archive.exists() else 0,
        "ar_rc": ar_p.returncode,
        "compile": compile_summary,
        "section_totals": section_check,
        "exported_l3_c_symbols": l3_c_exports,
        "all_undefined": sorted(all_undef),
        "external_undefined_not_resolved_by_l1_l2": missing_from_l1_l2,
        "l2_supplied_dependencies": sorted(s for s in l3_self_undef if s in l2_defined),
        "l1_supplied_dependencies": sorted(s for s in l3_self_undef if s in l1_defined),
        "kernel_prelink_dependencies_shared_with_l2": sorted(s for s in missing_from_l1_l2 if s in l2_undef),
        "unexpected_unresolved_symbols": non_l2_undef,
        "mod_init_symbols": mod_init,
    }
    (l3_base / "result.json").write_text(json.dumps(summary, indent=2) + "\n")
    (out / "compile_summary.json").write_text(json.dumps(summary, indent=2) + "\n")
    print(json.dumps({k: summary[k] for k in (
        "archive", "archive_size_bytes", "section_totals", "exported_l3_c_symbols",
        "unexpected_unresolved_symbols", "mod_init_symbols")}, indent=2), flush=True)

    ok = (
        ar_p.returncode == 0 and archive.exists() and archive.stat().st_size > 0
        and not non_l2_undef and not mod_init and section_check["limits_ok"]
    )
    return 0 if ok else 1


def main() -> int:
    if os.path.isdir("/work/drivers/MaliG615/src") and Path("/work").exists():
        return run_inside_container()
    env = dict(os.environ)
    env["MSYS_NO_PATHCONV"] = "1"
    env["MSYS2_ARG_CONV_EXCL"] = "*"
    subprocess.run(["docker", "start", "opd2405-build"], check=True, capture_output=True)
    p = subprocess.run(
        ["docker", "exec", "-e", "MSYS_NO_PATHCONV=1", "opd2405-build",
         "python3", "/work/drivers/MaliG615/L3_work/build_l3.py"],
        env=env,
    )
    return p.returncode


if __name__ == "__main__":
    sys.exit(main())
