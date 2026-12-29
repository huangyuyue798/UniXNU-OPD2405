#!/usr/bin/env python3
"""Build L2Fix (libOpdMaliL2Fix.a) and L3Fix (libOpdMaliL3Fix.a) in ring_fix/ ONLY.

Single-file -c compiles + llvm-ar rcs ONLY. Never links kernel.macho, never runs
kernel build/prelink scripts, never touches L2_work/L1 sources or builds, never runs adb/USB.
Also verifies Mach-O prelink footprints, C symbol parity, cross-archive and L1 symbol uniqueness.
"""
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys

EXTRA_FLAGS = [
    "-Wall", "-Wextra", "-Werror", "-Wshorten-64-to-32",
    "-Wno-unused-parameter", "-Wno-c99-designator",
    "-Wno-deprecated-volatile", "-Wno-missing-include-dirs",
    "-Wno-missing-designated-field-initializers",
]

ALLOWED_EXTRA_KERNEL = {
    "_memset", "_memcpy", "_bzero", "_strlen",
}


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


def macho_section_totals(obj_path: Path) -> dict:
    data = obj_path.read_bytes()
    magic = struct.unpack_from("<I", data, 0)[0]
    if magic != 0xFEEDFACF:
        return {"error": "not a 64-bit little-endian Mach-O object"}
    ncmds = struct.unpack_from("<I", data, 16)[0]
    off = 32
    totals = {
        "data_section_bytes": 0,          # exact __DATA,__data sum
        "data_nonzero_bytes": 0,          # all non-zerofill __DATA/__DATA_CONST sections
        "bss_common_bytes": 0,
        "cstring_bytes": 0,
        "text_code_bytes": 0,
        "mod_init_bytes": 0,
        "sections": {},
    }
    for _ in range(ncmds):
        cmd, cmdsize = struct.unpack_from("<II", data, off)
        if cmd == 0x19:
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
                    if segname == "__DATA" and sectname == "__data":
                        totals["data_section_bytes"] += size
                    if sectname == "__mod_init_func":
                        totals["mod_init_bytes"] += size
                if sectname == "__cstring":
                    totals["cstring_bytes"] += size
                if segname == "__TEXT" and sectname == "__text":
                    totals["text_code_bytes"] += size
        off += cmdsize
    totals.pop("error", None)
    return totals


def nm_defined(nm_tool: str, path: Path, external_only: bool = True) -> set:
    args = [nm_tool, "--defined-only"]
    if external_only:
        args.append("-g")
    args.append(str(path))
    p = subprocess.run(args, capture_output=True, text=True)
    out = set()
    for line in p.stdout.splitlines():
        parts = line.split()
        if len(parts) >= 3 and parts[-2] not in ("U",):
            out.add(parts[-1])
    return out


def nm_undefined(nm_tool: str, path: Path) -> set:
    p = subprocess.run([nm_tool, "-u", str(path)], capture_output=True, text=True)
    out = set()
    for l in p.stdout.splitlines():
        s = l.strip()
        if s and not s.endswith(":") and len(s.split()) == 1:
            out.add(s)
    return out


def find_tool(name: str) -> str:
    if Path(f"/usr/bin/{name}").exists():
        return f"/usr/bin/{name}"
    return shutil.which(name) or name


def run_inside_container() -> int:
    base = Path(__file__).resolve().parent
    l1_src = Path("/work/drivers/MaliG615/src")
    src_dir = base / "src"
    out = base / "build"
    tmp = base / "tmp"
    out.mkdir(parents=True, exist_ok=True)
    tmp.mkdir(parents=True, exist_ok=True)

    cpo = Path(
        "/work/repos/UniXNU-main/out/opd2405/macos-27.3-26C5035r/opd2405/tree/"
        "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json"
    )
    record, _ = json.JSONDecoder().raw_decode(cpo.read_text())

    nm_tool = find_tool("llvm-nm")
    ar = find_tool("llvm-ar")
    include_dirs = [src_dir, l1_src]

    def build_archive(label: str, source_names: list, archive_name: str) -> tuple:
        objects = []
        comp = {}
        sec_total = {
            "data_section_bytes": 0, "data_nonzero_bytes": 0,
            "bss_common_bytes": 0, "cstring_bytes": 0,
            "text_code_bytes": 0, "mod_init_bytes": 0,
        }
        for name in source_names:
            src = src_dir / name
            obj = out / (Path(name).stem + ".o")
            log = out / (Path(name).stem + ".compile.log")
            cmd = make_command(record, src, obj, include_dirs)
            (out / (Path(name).stem + ".args.json")).write_text(
                json.dumps({"cwd": record["directory"], "command": cmd}, indent=2) + "\n"
            )
            env = dict(os.environ)
            env["TMPDIR"] = str(tmp)
            proc = subprocess.run(cmd, cwd=record["directory"], env=env, capture_output=True, text=True)
            log.write_text(f"exit_code: {proc.returncode}\n--- STDOUT ---\n{proc.stdout}\n--- STDERR ---\n{proc.stderr}\n")
            st = macho_section_totals(obj) if proc.returncode == 0 and obj.exists() else {}
            for k in sec_total:
                sec_total[k] += st.get(k, 0)
            comp[name] = {
                "exit_code": proc.returncode,
                "stderr_tail": proc.stderr[-4000:],
                "macho_sections": {k: v for k, v in st.items() if k != "sections"} if st else {},
            }
            print(f"[compile] {label}/{name}: rc={proc.returncode} stderr_len={len(proc.stderr)}", flush=True)
            if proc.returncode != 0:
                print(proc.stderr[-8000:], flush=True)
                return None, {"compile_error": comp}
            objects.append(obj)

        archive = out / archive_name
        archive.unlink(missing_ok=True)
        ar_p = subprocess.run([ar, "rcs", str(archive), *[str(o) for o in objects]], capture_output=True, text=True)
        ext_defined = nm_defined(nm_tool, archive, external_only=True)
        all_defined = nm_defined(nm_tool, archive, external_only=False)
        undef = nm_undefined(nm_tool, archive)
        sec_check = dict(sec_total)
        sec_check["limits_ok"] = (
            sec_total["data_section_bytes"] < 8192
            and sec_total["data_nonzero_bytes"] < 8192
            and sec_total["bss_common_bytes"] < 32768
            and sec_total["cstring_bytes"] < 16384
            and sec_total["mod_init_bytes"] == 0
        )
        info = {
            "archive": str(archive),
            "exists": archive.exists(),
            "size_bytes": archive.stat().st_size if archive.exists() else 0,
            "ar_rc": ar_p.returncode,
            "compile": comp,
            "section_totals": sec_check,
            "external_defined": sorted(ext_defined),
            "all_defined": sorted(all_defined),
            "undefined": sorted(undef),
        }
        ok = (ar_p.returncode == 0 and archive.exists() and archive.stat().st_size > 0 and sec_check["limits_ok"])
        return (archive if ok else None), info

    l2_archive, l2_info = build_archive("L2Fix", ["OpdMaliL2.cpp", "OpdMaliUapiStub.cpp"], "libOpdMaliL2Fix.a")
    l3_archive, l3_info = build_archive("L3Fix", ["OpdMaliL3.cpp"], "libOpdMaliL3Fix.a")
    if l2_archive is None or l3_archive is None:
        (out / "compile_summary.json").write_text(json.dumps({"l2": l2_info, "l3": l3_info}, indent=2) + "\n")
        return 1

    # Reference external symbol sets from original L2/L3 archives and L1 archives.
    l2_orig_arc = Path("/work/drivers/MaliG615/L2_work/build/libOpdMaliL2.a")
    l3_orig_arc = Path("/work/drivers/MaliG615/L3_work/build/libOpdMaliL3.a")
    l1_archives = [
        Path("/work/drivers/MaliG615/build_check/libOpdMali.a"),
        Path("/work/repos/UniXNU-main/out/opd2405/macos-27.3-26C5035r/opd2405/tree/build/opd-mali/libOpdMali.a"),
    ]
    l2_orig_ext = nm_defined(nm_tool, l2_orig_arc, True)
    l3_orig_ext = nm_defined(nm_tool, l3_orig_arc, True)
    l1_defined = set()
    for p in l1_archives:
        if p.exists():
            l1_defined |= nm_defined(nm_tool, p, True)
    l1_undef = set()
    l2_orig_undef = set()
    for p in l1_archives:
        if p.exists():
            l1_undef |= nm_undefined(nm_tool, p)
    if l2_orig_arc.exists():
        l2_orig_undef = nm_undefined(nm_tool, l2_orig_arc)

    l2_ext = set(l2_info["external_defined"])
    l3_ext = set(l3_info["external_defined"])
    l2_all_def = set(l2_info["all_defined"])
    l3_all_def = set(l3_info["all_defined"])
    l2_undef = set(l2_info["undefined"])
    l3_undef = set(l3_info["undefined"])

    missing_orig_l2 = sorted(l2_orig_ext - l2_ext)
    missing_orig_l3 = sorted(l3_orig_ext - l3_ext)
    dup_l2_l3_ext = sorted(l2_ext & l3_ext)
    dup_l2_l3_all = sorted(l2_all_def & l3_all_def)
    dup_l2_l1 = sorted(l2_ext & l1_defined)
    dup_l3_l1 = sorted(l3_ext & l1_defined)
    l3_defines_l2_syms = sorted(s for s in l3_ext if s.startswith("_opd_mali_l2_") or s.startswith("_opd_mali_bo_") or s.startswith("_opd_mali_submit_") or s.startswith("_opd_mali_ring_"))
    mod_init = sorted(s for s in (l2_all_def | l3_all_def) if "mod_init" in s or "__GLOBAL__sub_I_" in s)

    # Undefined closure checks
    l2_unres = sorted(l2_undef - l2_all_def - l1_defined)
    l2_unres_unexpected = [s for s in l2_unres if s not in l2_orig_undef and s not in ALLOWED_EXTRA_KERNEL]
    l3_unres = sorted(l3_undef - l3_all_def - l1_defined - l2_ext)
    allowed_kern_for_l3 = l1_undef | l2_undef | l2_orig_undef | ALLOWED_EXTRA_KERNEL
    l3_unres_unexpected = [s for s in l3_unres if s not in allowed_kern_for_l3]
    # Also verify L3's internal references to L2 UAPI/helper symbols resolve from L2Fix (not original L2 missing them)
    l3_needs_l2fix = sorted(s for s in l3_undef if s.startswith("_opd_mali_") and s not in l3_all_def and s not in l1_defined)

    sym_ok = (
        not missing_orig_l2 and not missing_orig_l3
        and not dup_l2_l3_ext
        and not dup_l2_l1 and not dup_l3_l1
        and not l3_defines_l2_syms and not mod_init
        and not l2_unres_unexpected and not l3_unres_unexpected
        and "_opd_mali_submit_both" in l2_ext
        and "_opd_mali_ring_counters" in l2_ext
        and "_opd_mali_l2_terminate_group" in l2_ext
        and all(s in l2_ext for s in l3_needs_l2fix)
    )

    summary = {
        "archives": {"l2fix": l2_info, "l3fix": l3_info},
        "symbol_checks": {
            "ok": sym_ok,
            "missing_from_l2fix_vs_orig_l2": missing_orig_l2,
            "missing_from_l3fix_vs_orig_l3": missing_orig_l3,
            "l2fix_new_external_symbols_vs_orig": sorted(l2_ext - l2_orig_ext),
            "duplicate_external_between_l2fix_l3fix": dup_l2_l3_ext,
            "duplicate_any_defined_between_l2fix_l3fix": dup_l2_l3_all,
            "duplicate_l2fix_with_libOpdMali_a": dup_l2_l1,
            "duplicate_l3fix_with_libOpdMali_a": dup_l3_l1,
            "l3fix_defines_l2_api": l3_defines_l2_syms,
            "mod_init_symbols": mod_init,
            "l2fix_external_undefined_not_in_l1": l2_unres,
            "l2fix_unexpected_unresolved": l2_unres_unexpected,
            "l3fix_external_undefined_not_in_l1_or_l2fix": l3_unres,
            "l3fix_unexpected_unresolved": l3_unres_unexpected,
            "l3fix_l2fix_supplied_symbols": l3_needs_l2fix,
        },
        "overall_ok": sym_ok and l2_info["section_totals"]["limits_ok"] and l3_info["section_totals"]["limits_ok"],
    }
    (out / "compile_summary.json").write_text(json.dumps(summary, indent=2) + "\n")
    print(json.dumps({
        "overall_ok": summary["overall_ok"],
        "l2_sections": l2_info["section_totals"],
        "l3_sections": l3_info["section_totals"],
        "symbol_checks": summary["symbol_checks"],
    }, indent=2), flush=True)
    return 0 if summary["overall_ok"] else 1


def main() -> int:
    if os.path.isdir("/work/drivers/MaliG615/src") and Path("/work").exists():
        return run_inside_container()
    env = dict(os.environ)
    env["MSYS_NO_PATHCONV"] = "1"
    env["MSYS2_ARG_CONV_EXCL"] = "*"
    p = subprocess.run(
        ["docker", "exec", "-e", "MSYS_NO_PATHCONV=1", "opd2405-build",
         "python3", "/work/drivers/MaliG615/L3_work/ring_fix/build_fix.py"],
        env=env,
    )
    return p.returncode


if __name__ == "__main__":
    sys.exit(main())
