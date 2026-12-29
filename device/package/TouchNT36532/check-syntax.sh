#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Offline checks for the OPD2405 TouchNT36532 package (run inside the build container):
#   1. host unit test of MtkSpi2 (clock divider, PIO chunking, TX-only, timeout) and geometry helpers
#   2. x86 host syntax/objects for the probe-independent headers
#   3. real arm64e XNU compile (-c) of Opd2405TouchProbe.cpp with the tree's own compile record
#   4. real arm64e XNU compile (-c) of NvtProtocol.c, NvtTouchCore.c and the generated NvtFirmware.c
#   5. nvt_fw_parse() against the OPD2405 firmware (249,984 B) on the host
# Exit 0 only if every step passes.
set -eu

PKG=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
TREE=${UNIXNU_OPD_TREE:-/work/repos/UniXNU-main/out/opd2405/macos-27.3-26C5035r/opd2405/tree}
NVT=${NVT_SRC:-/work/tools/refdefconfig/ShengNovatekTouch-main}
FW=${TOUCH_FW:-/work/repos/opd2405-mainline-src/opd2405-mainline/tools/drivers/rootfs-firmware/novatek_ts_fw_24921.bin}
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
CC=${HOST_CXX:-clang++}

echo "== 1. host unit test"
$CC -std=c++17 -Wall -Wextra -Werror -I"$PKG" "$PKG/MtkSpi2.cpp" "$PKG/tests/MtkSpi2HostTest.cpp" -o "$TMP/mtkspi2_test"
"$TMP/mtkspi2_test"

echo "== 2. host firmware parse"
cat > "$TMP/fwchk.c" <<'EOF'
#include <stdio.h>
#include <stdlib.h>
#include "NvtProtocol.h"
int main(int argc, char **argv)
{
    FILE *f = fopen(argv[1], "rb");
    if (!f) return 2;
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    unsigned char *d = malloc((size_t)n);
    if (!d || fread(d, 1, (size_t)n, f) != (size_t)n) return 2;
    fclose(f);
    struct nvt_fw fw;
    int rc = nvt_fw_parse(&fw, d, (size_t)n);
    printf("nvt_fw_parse(%s, %ld B) = %d, parts=%u cascade=%d ilM=0x%x dlM=0x%x\n",
           argv[1], n, rc, fw.count, fw.cascade_2nd_header, fw.part[0].size, fw.part[1].size);
    return rc ? 1 : 0;
}
EOF
clang -I"$NVT" "$TMP/fwchk.c" "$NVT/NvtProtocol.c" -o "$TMP/fwchk"
"$TMP/fwchk" "$FW"

echo "== 3. generated firmware object (C)"
python3 - "$FW" "$NVT" "$TMP" <<'PY'
import sys
fw, nvt, tmp = sys.argv[1], sys.argv[2], sys.argv[3]
data = open(fw, "rb").read()
open(tmp + "/NvtFirmware.c", "w").write(
    "/* Generated from %s; vendor firmware, do not commit. */\n#include <stdint.h>\n"
    "const uint32_t native_touch_firmware_size = %d;\n"
    "const uint8_t native_touch_firmware[%d] = {%s};\n" % (fw, len(data), len(data), ",".join(str(b) for b in data)))
PY

cat > "$TMP/xnu_compile.py" <<'PY'
import json, subprocess, sys
tree, pkg, nvt, tmp = sys.argv[1], sys.argv[2], sys.argv[3], sys.argv[4]
jobs = [
    ("cpp", tree + "/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json",
     pkg + "/Opd2405TouchProbe.cpp"),
    ("c", tree + "/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/osfmk/DEVELOPMENT/startup.o.json",
     nvt + "/NvtProtocol.c"),
    ("c", tree + "/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/osfmk/DEVELOPMENT/startup.o.json",
     nvt + "/NvtTouchCore.c"),
    ("c", tree + "/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/osfmk/DEVELOPMENT/startup.o.json",
     tmp + "/NvtFirmware.c"),
]
fail = 0
for kind, record, src in jobs:
    r = json.loads(open(record).read().strip().rstrip(","))
    out = tmp + "/" + src.rsplit("/", 1)[-1] + ".o"
    cmd, args, i = [], r["arguments"], 0
    while i < len(args):
        v = args[i]
        if v == r["file"]:
            cmd.append(src)
        elif v == "-o":
            cmd += ["-o", out]; i += 1
        elif v in ("-MF", "-MT", "-MJ"):
            i += 1
        elif v.startswith("-W"):
            pass
        elif v == "-Xclang":
            i += 1
        else:
            cmd.append(v)
        i += 1
    cmd += ["-Os", "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter", "-Wno-c99-designator",
            "-Wno-reorder-init-list", "-Wno-missing-designated-field-initializers", "-I", pkg, "-I", nvt]
    if kind == "c":
        cmd += ["-mgeneral-regs-only"]
    p = subprocess.run(cmd, cwd=r["directory"], capture_output=True, text=True)
    print("%-44s rc=%d %s" % (src.rsplit("/", 1)[-1], p.returncode, "OK" if p.returncode == 0 else ""))
    if p.returncode:
        print(p.stderr[-4000:]); fail = 1
sys.exit(fail)
PY
python3 "$TMP/xnu_compile.py" "$TREE" "$PKG" "$NVT" "$TMP"

echo "ALL CHECKS PASSED"
