#!/usr/bin/env python3
import os  # added for portable OPD_WORKSPACE/OPD_SERIAL env configuration
"""Build the OPD2405 MtkUfs archive (link + read-only SHNGROOT window block devices) for the kernel link.

Outputs build/sheng-ufs/libShengUfs.a (force-loaded into com.apple.kernel by build-xnu-4k-baseline.sh).

Block-device ABI strategy (mirrors upstream scripts/build-sheng-source-storage.py):
- MtkUfsPlatform/MtkUfsGpt/MtkUfsTransport/MtkUfsDriver compile with the normal kernel flags.
- IOBlockStorageDevice.cpp comes from pinned IOStorageFamily source, compiled with TARGET_OS_OSX=1
  (macOS vtable layout: doLockUnlockMedia/reportLockability/reportPollRequirements + IOStorage fields),
  with its metaclass renamed to "UniXNUBlockStorageDevice" whose superclass is the prelinked
  IOBlockStorageDevice metaclass (resolved at runtime via OSMetaClass::getMetaClassWithName).
- MtkUfsBlock.cpp subclasses that IOBlockStorageDevice with the same TARGET_OS_OSX=1 ABI.
- Both .o files have __DATA,__mod_init_func stripped and their __GLOBAL__sub_I_* exported so metaclass
  constructors run lazily on first use (after IOStorageFamily is already registered), never at boot.
"""
import argparse
import json
from pathlib import Path
import shutil
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
SOURCES = ["MtkUfsPlatform.cpp", "MtkUfsGpt.cpp", "MtkUfsTransport.cpp", "MtkUfsDriver.cpp"]
EXTRA_FLAGS = [
    "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter", "-Wno-c99-designator",
    "-Wno-reorder-init-list", "-Wno-deprecated-enum-enum-conversion",
    "-Wno-unnecessary-virtual-specifier", "-Wno-missing-designated-field-initializers",
    "-Wno-deprecated-volatile", "-Wno-unused-but-set-global",
]

BASE_MACRO = "OSDefineMetaClassAndAbstractStructors(IOBlockStorageDevice,IOService)"
BASE_REPLACEMENT = """
extern "C" const OSMetaClass *native_source_storage_parent(void);
OSDefineMetaClassWithInit(IOBlockStorageDevice, IOService, )
IOBlockStorageDevice::MetaClass::MetaClass()
    : OSMetaClass("UniXNUBlockStorageDevice", native_source_storage_parent(), sizeof(IOBlockStorageDevice)) {}
OSDefineAbstractStructors(IOBlockStorageDevice, IOService)
OSDefineOperatorMethods(IOBlockStorageDevice)
"""


def find_storage_source(tree: Path) -> Path:
    candidates = [tree / "refer/IOStorageFamily"]
    for anc in tree.parents:
        feeds = anc / "feeds"
        if feeds.is_dir():
            candidates += sorted(feeds.glob("IOStorageFamily-*"))
    extra = Path("/work/repos/UniXNU-main/out/feeds")
    if extra.is_dir():
        candidates += sorted(extra.glob("IOStorageFamily-*"))
    for c in candidates:
        if (c / "IOBlockStorageDevice.cpp").is_file() and (c / "IOBlockStorageDevice.h").is_file():
            return c.resolve()
    raise SystemExit(f"build-mtk-ufs: IOStorageFamily source not found (looked in {candidates})")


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
            index += 1
            continue
        else:
            command.append(value)
        index += 1
    return command


def run_checked(cmd: list, cwd: str, log_path: Path):
    result = subprocess.run(cmd, cwd=cwd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    log_path.write_text(result.stdout)
    if result.returncode:
        raise SystemExit(f"build-mtk-ufs: command failed ({' '.join(map(str, cmd[:4]))}...):\n{result.stdout[-5000:]}")
    return result.stdout


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--tree", type=Path, default=ROOT)
    parser.add_argument("--out", type=Path, default=None)
    parser.add_argument("--sources", type=Path, default=None)
    args = parser.parse_args()
    tree = args.tree.resolve()
    out = (args.out or tree / "build/sheng-ufs").resolve()
    out.mkdir(parents=True, exist_ok=True)
    candidates = [args.sources] if args.sources else []
    candidates += [tree / "kits/opd2405/MtkUfs", tree / "package/MtkUfs", ROOT / "package/MtkUfs",
                   tree / "drivers/MtkUfs"]
    source_dir = next((p for p in candidates if p and (p / "MtkUfsDriver.cpp").is_file()), None)
    if source_dir is None:
        raise SystemExit("build-mtk-ufs: package/MtkUfs not found")
    source_dir = source_dir.resolve()
    record_path = tree / "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json"
    if not record_path.is_file():
        raise SystemExit(f"build-mtk-ufs: compile record missing: {record_path}")
    record = json.loads(record_path.read_text().strip().rstrip(","))
    if not Path(record["arguments"][0]).exists():
        raise SystemExit("build-mtk-ufs: kernel compiler missing: " + record["arguments"][0])

    objects = []
    for name in SOURCES:
        source = source_dir / name
        if not source.is_file():
            raise SystemExit(f"build-mtk-ufs: source missing: {source}")
        destination = out / (Path(name).stem + ".o")
        command = make_command(record, source, destination)
        command += ["-I", str(source_dir)] + EXTRA_FLAGS
        (out / (Path(name).stem + ".compile-command.json")).write_text(json.dumps(command, indent=2) + "\n")
        run_checked(command, record["directory"], out / (Path(name).stem + ".compile.log"))
        if not destination.is_file() or destination.stat().st_size == 0:
            raise SystemExit(f"build-mtk-ufs: {name} produced no object")
        objects.append(destination)
        print(f"MtkUfs: compiled {name}", flush=True)

    # ---- Read-only window block device support ----
    storage_src = find_storage_source(tree)
    print(f"MtkUfs: IOStorageFamily source = {storage_src}", flush=True)
    hdr_root = out / "ibsd-headers"
    storage_inc = hdr_root / "include"
    shutil.rmtree(hdr_root, ignore_errors=True)
    (storage_inc / "IOKit/storage").mkdir(parents=True)
    for h in sorted(storage_src.glob("*.h")):
        shutil.copyfile(h, storage_inc / "IOKit/storage" / h.name)
    tc = tree / ".cache/fakeroot/usr/include/TargetConditionals.h"
    if tc.is_file():
        shutil.copyfile(tc, storage_inc / "TargetConditionals.h")
    macos_target = hdr_root / "macos-target.h"
    macos_target.write_text(
        "/* macOS IOStorageFamily ABI on the iOS-triple kernel (must precede storage headers). */\n"
        "#include <TargetConditionals.h>\n#undef TARGET_OS_OSX\n#define TARGET_OS_OSX 1\n")

    ibsd_gen_dir = out / "ibsd-src"
    ibsd_gen_dir.mkdir(parents=True, exist_ok=True)
    original = (storage_src / "IOBlockStorageDevice.cpp").read_text()
    if original.count(BASE_MACRO) != 1:
        raise SystemExit("build-mtk-ufs: pinned IOBlockStorageDevice metaclass macro mismatch")
    ibsd_cpp = ibsd_gen_dir / "IOBlockStorageDevice.cpp"
    ibsd_cpp.write_text(original.replace(BASE_MACRO, BASE_REPLACEMENT) + """

// Deferred startup wrapper: references this TU's local __GLOBAL__sub_I_ symbol by asm label.
extern "C" void opd_ibsd_static_init_local(void) __asm__("__GLOBAL__sub_I_IOBlockStorageDevice.cpp");
extern "C" void opd_call_ibsd_static_init(void) { opd_ibsd_static_init_local(); }
""")

    nm_tool = shutil.which("llvm-nm") or "llvm-nm"

    def neutralize_mod_init(src_obj: Path, dst_obj: Path):
        data = bytearray(src_obj.read_bytes())
        magic, _, _, _, ncmds, _, _, _ = __import__("struct").unpack_from("<8I", data, 0)
        if magic != 0xFEEDFACF:
            raise SystemExit(f"build-mtk-ufs: {src_obj} is not 64-bit Mach-O")
        import struct
        off = 32
        patched = 0
        for _ in range(ncmds):
            cmd, cmdsize = struct.unpack_from("<II", data, off)
            if cmd == 0x19:  # LC_SEGMENT_64
                nsects = struct.unpack_from("<I", data, off + 64)[0]
                so = off + 72
                for _s in range(nsects):
                    sect_raw = bytes(data[so:so + 16])
                    sect = sect_raw.split(b"\0")[0]
                    fl_off = so + 64
                    fl = struct.unpack_from("<I", data, fl_off)[0]
                    if sect == b"__mod_init_func" or (fl & 0xFF) == 0x9:  # S_MOD_INIT_FUNC_POINTERS
                        data[so:so + 16] = b"__opd_deferred\0\0"
                        struct.pack_into("<I", data, fl_off, fl & ~0xFF)
                        patched += 1
                    so += 80
            off += cmdsize
        if patched == 0:
            raise SystemExit(f"build-mtk-ufs: {src_obj} had no __mod_init_func section to defer")
        # Verify after patch: no section named __mod_init_func and no S_MOD_INIT_FUNC_POINTERS left.
        off = 32
        for _ in range(ncmds):
            cmd, cmdsize = struct.unpack_from("<II", data, off)
            if cmd == 0x19:
                nsects = struct.unpack_from("<I", data, off + 64)[0]
                so = off + 72
                for _s in range(nsects):
                    sect = bytes(data[so:so + 16]).split(b"\0")[0]
                    fl = struct.unpack_from("<I", data, so + 64)[0]
                    if sect == b"__mod_init_func" or (fl & 0xFF) == 0x9:
                        raise SystemExit(f"build-mtk-ufs: neutralization failed on {src_obj}")
                    so += 80
            off += cmdsize
        dst_obj.write_bytes(data)
        return patched

    storage_specs = [
        (ibsd_cpp, "IBSD-base",
         ["-I", str(storage_inc), "-include", str(macos_target)] + EXTRA_FLAGS + ["-Wno-error"],
         "opd_call_ibsd_static_init"),
        (source_dir / "MtkUfsBlock.cpp", "MtkUfsBlock",
         ["-I", str(source_dir), "-I", str(storage_inc), "-include", str(macos_target)] + EXTRA_FLAGS,
         "opd_call_mtbblock_static_init"),
    ]
    for source, label, extra, export_sym in storage_specs:
        if not source.is_file():
            raise SystemExit(f"build-mtk-ufs: missing {source}")
        raw_obj = out / (label + ".raw.o")
        final_obj = out / (label + ".o")
        cmd = make_command(record, source, raw_obj)
        cmd[1:1] = ["-I", str(storage_inc)]
        cmd += extra
        (out / (label + ".compile-command.json")).write_text(json.dumps(cmd, indent=2) + "\n")
        run_checked(cmd, record["directory"], out / (label + ".compile.log"))

        n_patch = neutralize_mod_init(raw_obj, final_obj)
        syms = run_checked([nm_tool, "-g", str(final_obj)], record["directory"],
                           out / (label + ".symbols.log"))
        if export_sym not in syms:
            raise SystemExit(f"build-mtk-ufs: expected exported symbol {export_sym} missing in {label}")
        undef = [l.strip() for l in syms.splitlines() if " U " in l]
        print(f"MtkUfs: {label} compiled; {n_patch} mod_init section(s) deferred; undefined imports ({len(undef)}): "
              + ", ".join(x.split()[-1] for x in undef[:50]), flush=True)
        objects.append(final_obj)

    # WP53: compile Nayuki qrcodegen.c in freestanding C mode and pack into libShengUfs.a
    qr_src = source_dir / "qr/qrcodegen.c"
    qr_obj = out / "qrcodegen.o"
    qr_cmd = make_command(record, qr_src, qr_obj)
    cleaned = []
    skip_next = False
    for item in qr_cmd:
        if skip_next:
            skip_next = False
            continue
        if item == "-x":
            skip_next = True
            continue
        if item.startswith("-std="):
            continue
        cleaned.append(item)
    qr_cmd = []
    for item in cleaned:
        if item == str(qr_src):
            qr_cmd.extend(["-x", "c"])
        qr_cmd.append(item)
    qr_cmd += ["-I", str(source_dir / "qr"), "-std=c11", "-DNDEBUG", "-Wno-error", "-Wno-everything"]
    run_checked(qr_cmd, record["directory"], out / "qrcodegen.compile.log")
    objects.append(qr_obj)
    print(f"MtkUfs: compiled qrcodegen.c -> {qr_obj}", flush=True)

    archive = out / "libShengUfs.a"
    archive.unlink(missing_ok=True)
    ar = shutil.which("llvm-ar") or shutil.which("ar") or "ar"
    subprocess.run([ar, "rcs", str(archive), *[str(o) for o in objects]], check=True)
    print(f"MtkUfs: wrote {archive} ({archive.stat().st_size} bytes, {len(objects)} objects)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
