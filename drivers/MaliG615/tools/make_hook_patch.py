#!/usr/bin/env python3
import os  # added for portable OPD_WORKSPACE/OPD_SERIAL env configuration
"""Generate bsd_init.c hook unified diff and dry-run on an ISOLATED copy under build_check/."""
import difflib
import json
from pathlib import Path
import shutil
import subprocess

M = Path(__file__).resolve().parents[1]
XWORK = (M.parents[1] / "repos/UniXNU-main/out/opd2405/macos-27.3-26C5035r/opd2405/tree/"
         ".cache/xnu-work")

src_file = XWORK / "bsd/kern/bsd_init.c"
orig = src_file.read_text(encoding="utf-8").splitlines(keepends=True)

target_idx = None
for i, line in enumerate(orig):
    if line.strip() == "#if CONFIG_PROC_UUID_POLICY":
        j = i - 1
        while orig[j].strip() == "":
            j -= 1
        assert orig[j].strip() == "#endif", f"unexpected anchor line: {orig[j]!r}"
        target_idx = j
        break
assert target_idx is not None

hook = [
    "\n",
    "\t/* OPD Mali-G615 L0/L1 probe: boot-arg gated (-opd_mali_probe), spawns a bounded worker and returns immediately. */\n",
    "\t{\n",
    "\t\textern void opd_mali_probe_entry(void);\n",
    "\t\topd_mali_probe_entry();\n",
    "\t}\n",
]
new = orig[:target_idx + 1] + hook + orig[target_idx + 1:]

patch_lines = list(difflib.unified_diff(orig, new, fromfile="a/bsd/kern/bsd_init.c",
                                        tofile="b/bsd/kern/bsd_init.c", n=3))
patch_text = ("diff --git a/bsd/kern/bsd_init.c b/bsd/kern/bsd_init.c\n"
              "--- a/bsd/kern/bsd_init.c\n+++ b/bsd/kern/bsd_init.c\n" + "".join(patch_lines[2:]))

patch_dir = M / "patches"
patch_dir.mkdir(exist_ok=True)
patch_path = patch_dir / "0001-opd2405-mali-probe-entry.patch"
patch_path.write_text(patch_text, encoding="utf-8", newline="\n")

dry = M / "build_check/patch_dryrun"
if dry.exists():
    shutil.rmtree(dry)
(dry / "bsd/kern").mkdir(parents=True)
shutil.copyfile(src_file, dry / "bsd/kern/bsd_init.c")

p1 = subprocess.run(["git", "apply", "--check", "--verbose", str(patch_path)],
                    cwd=str(dry), capture_output=True, text=True)
p2 = subprocess.run(["git", "apply", "--verbose", str(patch_path)],
                    cwd=str(dry), capture_output=True, text=True)
applied_text = (dry / "bsd/kern/bsd_init.c").read_text(encoding="utf-8")
orig_xwork_after = src_file.read_text(encoding="utf-8")

report = {
    "patch_file": str(patch_path),
    "dryrun_check_rc": p1.returncode,
    "dryrun_check_out": p1.stdout + p1.stderr,
    "dryrun_apply_rc": p2.returncode,
    "hook_present_in_isolated_copy": "opd_mali_probe_entry();" in applied_text,
    "real_xnu_work_untouched": orig_xwork_after.splitlines(keepends=True) == orig,
}
(M / "build_check/patch_dryrun_result.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
print(patch_text)
print(json.dumps(report, indent=2))
