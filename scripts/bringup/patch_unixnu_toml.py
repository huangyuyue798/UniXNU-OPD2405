import os  # added for portable OPD_WORKSPACE/OPD_SERIAL env configuration
import subprocess
import sys
from pathlib import Path

img = sys.argv[1]
tmp = Path("/tmp/unixnu_w15.toml")
subprocess.run(["mcopy", "-o", "-i", img, "::/EFI/UniXNU/unixnu.toml", str(tmp)], check=True)
text = tmp.read_text(encoding="utf-8")
out = []
changed = False
for line in text.splitlines():
    if line.strip().startswith("args") and "=" in line:
        val = line.split("=", 1)[1].strip()
        assert val.startswith('"') and val.endswith('"'), val
        s = val[1:-1]
        if "native-ufs-probe" not in s:
            s = s + " native-ufs-probe=2 mtk-ufs-refclk=1"
        if "-opd_mali_probe" not in s:
            s = s + " -opd_mali_probe opd_mali_stage=3"
        if "launchd_log_serial" not in s:
            s = s + " launchd_log_serial=1 timebase-hz=24000000"
        s = " ".join(tok for tok in s.split() if not (tok.startswith("deny-exec=") or tok.startswith("exec-stand-in=") or tok.startswith("opd-usr-bindfs=") or tok.startswith("sandbox_enforce=") or tok.startswith("touch=") or tok.startswith("opd-block") or tok.startswith("opd-launchd-iodump=") or tok.startswith("opd-lib-bind=")))
        s = s + " opd-usr-bindfs=0 sandbox_enforce=0"
        extra = __import__("os").environ.get("OPD_EXTRA_BOOT_ARGS", "").strip()
        if extra:
            s = s + " " + " ".join(extra.split())
        deny_csv = "/usr/libexec/mobileactivationd,/usr/libexec/cryptexd,/usr/libexec/wifip2pd,/System/Library/Filesystems/apfs.fs/Contents/Resources/apfs_boot_util,/usr/libexec/init_data_protection"
        assert len(deny_csv) < 250, len(deny_csv)
        s = s + " exec-stand-in=/private/apfs_noop deny-exec=" + deny_csv
        # NEVER pass cs_enforcement_disable: AMFI panics on it ("can't has cs_enforcement_disable").
        # Strip any stale token from args.
        s = " ".join(tok for tok in s.split() if not tok.startswith("cs_enforcement_disable"))
        line = 'args = "' + s + '"'
        changed = True
    out.append(line)
assert changed, "args line not found"
tmp.write_text("\n".join(out) + "\n", encoding="utf-8")
subprocess.run(["mcopy", "-o", "-i", img, str(tmp), "::/EFI/UniXNU/unixnu.toml"], check=True)

chk = Path("/tmp/unixnu_w15_chk.toml")
subprocess.run(["mcopy", "-o", "-i", img, "::/EFI/UniXNU/unixnu.toml", str(chk)], check=True)
c = chk.read_text(encoding="utf-8")
assert "native-ufs-probe=2" in c, "readback verification failed"
assert "-opd_mali_probe" in c and "opd_mali_stage=3" in c, "mali boot-arg readback failed"
assert "cs_enforcement_disable" not in c, "cs_enforcement_disable must be absent!"
print("UNIXNU_TOML_PATCH_OK")
for l in c.splitlines():
    if l.startswith("args"):
        print("  " + l)
