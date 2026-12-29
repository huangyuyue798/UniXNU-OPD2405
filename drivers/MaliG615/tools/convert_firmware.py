#!/usr/bin/env python3
import os  # added for portable OPD_WORKSPACE/OPD_SERIAL env configuration
"""Convert mali_csffw.bin into src/mali_csffw_blob.h and verify byte-exact round trip.

Only reads the reference firmware; only writes inside drivers/MaliG615/.
"""
import hashlib
import json
from pathlib import Path
import re
import sys

MALI_DIR = Path(__file__).resolve().parents[1]
ROOT = MALI_DIR.parents[1]
FW = (ROOT / "repos/opd2405-mainline-src/opd2405-mainline/tools/drivers/"
      "gpu-enable/firmware/mali_csffw.bin")
FW_ARCH = FW.parent / "arm/mali/arch11.8/mali_csffw.bin"
OUT = MALI_DIR / "src/mali_csffw_blob.h"
EXPECTED_LEN = 290816


def main():
    data = FW.read_bytes()
    sha = hashlib.sha256(data).hexdigest()
    assert len(data) == EXPECTED_LEN, f"unexpected size {len(data)}"
    if FW_ARCH.is_file():
        arch_data = FW_ARCH.read_bytes()
        assert hashlib.sha256(arch_data).hexdigest() == sha, "arch11.8 copy differs!"

    lines = [
        "/* Auto-generated from mali_csffw.bin by tools/convert_firmware.py. Do not edit. */",
        "/* CSF interface v2.5.0, 290816 bytes, SHA-256: " + sha + " */",
        "#ifndef OPD_MALI_CSFFW_BLOB_H",
        "#define OPD_MALI_CSFFW_BLOB_H",
        "",
        "static const unsigned char mali_csffw_bin[] = {",
    ]
    for i in range(0, len(data), 12):
        chunk = data[i:i + 12]
        lines.append("    " + ", ".join(f"0x{b:02x}" for b in chunk) + ",")
    lines += [
        "};",
        f"static const unsigned int mali_csffw_bin_len = {len(data)}U;",
        f'/* Original SHA-256: "{sha}" */',
        "",
        "#endif /* OPD_MALI_CSFFW_BLOB_H */",
        "",
    ]
    OUT.write_text("\n".join(lines), encoding="ascii")

    # Round-trip verification: parse hex bytes back out of the generated header.
    text = OUT.read_text(encoding="ascii")
    arr_body = text.split("mali_csffw_bin[] = {", 1)[1].split("};", 1)[0]
    recovered = bytes(int(tok, 16) for tok in re.findall(r"0x[0-9a-f]{2}", arr_body))
    rec_sha = hashlib.sha256(recovered).hexdigest()
    m = re.search(r"mali_csffw_bin_len\s*=\s*(\d+)U", text)
    declared_len = int(m.group(1)) if m else -1

    ok = (recovered == data and rec_sha == sha and declared_len == len(data))
    report = {
        "source": str(FW),
        "output": str(OUT),
        "source_size": len(data),
        "declared_len": declared_len,
        "recovered_size": len(recovered),
        "source_sha256": sha,
        "recovered_sha256": rec_sha,
        "byte_identical": recovered == data,
        "ok": ok,
    }
    report_path = MALI_DIR / "build_check/fw_blob_verify.json"
    report_path.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(json.dumps(report, indent=2))
    if not ok:
        sys.exit(1)


if __name__ == "__main__":
    main()
