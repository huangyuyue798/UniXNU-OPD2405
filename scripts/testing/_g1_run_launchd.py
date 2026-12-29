#!/usr/bin/env python3
import os  # added for portable OPD_WORKSPACE/OPD_SERIAL env configuration
"""G1 runner: pre-check ColorOS _a root, run unixnu_shell.py --launchd --timeout T, save tag artifacts.
Fallback pulls boot_b last 64 pages directly if unixnu_shell timed out before pull.
"""
import hashlib, json, struct, subprocess, sys, time
from pathlib import Path

R = Path(os.environ.get("OPD_WORKSPACE", "."))
T = R / "tools"
ADB = T / "platform-tools" / "adb.exe"
SERIAL = os.environ.get("OPD_SERIAL", "YOUR_DEVICE_SERIAL")
BY_NAME = "/dev/block/by-name/boot_b"

TAG = sys.argv[1]
IMG = Path(sys.argv[2])
WIN_SEC = int(sys.argv[3]) if len(sys.argv) > 3 else 120

done_file = T / f"_g1_run_{TAG}.done.json"
if done_file.exists():
    done_file.unlink()


def adb_shell(cmd, timeout=15):
    p = subprocess.run([str(ADB), "-s", SERIAL, "shell", cmd], capture_output=True, timeout=timeout)
    return p.returncode, p.stdout.decode("utf-8", "replace").strip()


def adb_root_state():
    try:
        p = subprocess.run([str(ADB), "-s", SERIAL, "get-state"], capture_output=True, text=True, timeout=8)
        s = p.stdout.strip()
        if s != "device":
            return {"state": s}
        _, uid = adb_shell("id -u")
        _, slot = adb_shell("getprop ro.boot.slot_suffix")
        _, bc = adb_shell("getprop sys.boot_completed")
        return {"state": s, "uid": uid.splitlines()[-1] if uid else "", "slot": slot.splitlines()[-1] if slot else "",
                "boot_completed": bc.splitlines()[-1] if bc else ""}
    except Exception as e:
        return {"err": str(e)}


st = adb_root_state()
print("PRE_STATE:", st, flush=True)
if st.get("uid") != "0" or st.get("slot") != "_a" or st.get("boot_completed") != "1":
    done_file.write_text(json.dumps({"ok": False, "reason": "pre_state", "pre": st}))
    sys.exit(2)

assert IMG.is_file(), f"missing image {IMG}"
img_sha = hashlib.sha256(IMG.read_bytes()).hexdigest()
print(f"IMAGE: {IMG} size={IMG.stat().st_size} sha256={img_sha}", flush=True)

# Remove stale pull artifacts so we never confuse them with current-run data
for f in (T / "_opd_log_tail_pull.bin", T / "opd_log_latest.txt"):
    if f.exists():
        f.unlink()

cmd = [sys.executable, "-u", str(T / "unixnu_shell.py"), "--flash-image", str(IMG),
       "--launchd", "--timeout", str(WIN_SEC), "--cycle-timeout", str(WIN_SEC + 300)]
print("CMD:", " ".join(cmd), flush=True)
t0 = time.time()
r = subprocess.run(cmd, cwd=str(T))
el = time.time() - t0
print(f"UNIXNU_SHELL_EXITED rc={r.returncode} wall={el:.1f}s", flush=True)

res = {"rc": r.returncode, "wall_s": el, "image_sha256": img_sha, "tag": TAG, "win_sec": WIN_SEC}

pull_src = T / "_opd_log_tail_pull.bin"
log_src = T / "opd_log_latest.txt"
if not pull_src.exists():
    # Fallback: if device is on ColorOS _a root, pull raw tail directly (covers non-OPDLOG01 or timeout)
    pst = adb_root_state()
    print("FALLBACK PULL CHECK post state:", pst, flush=True)
    if pst.get("uid") == "0" and pst.get("slot") == "_a":
        rc, so = adb_shell(f"blockdev --getsize64 {BY_NAME}", timeout=10)
        psz = 0
        for line in so.splitlines()[::-1]:
            if line.strip().isdigit():
                psz = int(line.strip()); break
        if psz:
            skip = psz // 4096 - 64
            tmp_dev = "/data/local/tmp/.g1_fb_tail.bin"
            adb_shell(f"dd if={BY_NAME} of={tmp_dev} bs=4096 skip={skip} count=64 2>/dev/null && chmod 0644 {tmp_dev}", timeout=30)
            subprocess.run([str(ADB), "-s", SERIAL, "pull", tmp_dev, str(pull_src)], capture_output=True, timeout=30)
            adb_shell(f"rm -f {tmp_dev}", timeout=10)
            print("FALLBACK raw pull done, size=", pull_src.stat().st_size if pull_src.exists() else 0, flush=True)

if pull_src.exists():
    pb = pull_src.read_bytes()
    dst = T / f"_pull_{TAG}.bin"
    dst.write_bytes(pb)
    res["pull_size"] = len(pb)
    res["pull_sha256"] = hashlib.sha256(pb).hexdigest()
    if len(pb) == 262144 and pb[:8] == b"OPDLOG01":
        seq, n, csum, part_b = struct.unpack_from("<IIII", pb, 8)
        body = pb[4096:4096 + min(n, 262144 - 4096)]
        res["opdlog_seq"] = seq
        res["opdlog_n"] = n
        res["opdlog_checksum_ok"] = (sum(body) & 0xFFFFFFFF) == csum
        (T / f"log_{TAG}.txt").write_text(body.decode("utf-8", "replace"), encoding="utf-8")
    elif log_src.exists():
        (T / f"log_{TAG}.txt").write_bytes(log_src.read_bytes())
    print(f"SAVED pull ({len(pb)} B, sha256={res['pull_sha256'][:16]}, checksum_ok={res.get('opdlog_checksum_ok')})", flush=True)
else:
    res["pull_size"] = 0

res["post_state"] = adb_root_state()
res["ok"] = res.get("pull_size") == 262144
done_file.write_text(json.dumps(res, indent=2))
print("G1_RUN_DONE", json.dumps(res), flush=True)
