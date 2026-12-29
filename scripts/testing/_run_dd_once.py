#!/usr/bin/env python3
import os  # added for portable OPD_WORKSPACE/OPD_SERIAL env configuration
"""ColorOS root dd boot_b -> patch switch_misc_to_b_via_adb _b tries=1 -> run unixnu_shell.py (no fastboot)."""
import hashlib, json, struct, subprocess, sys, time
from pathlib import Path

R = Path(os.environ.get("OPD_WORKSPACE", "."))
T = R / "tools"
ADB = T / "platform-tools" / "adb.exe"
SERIAL = os.environ.get("OPD_SERIAL", "YOUR_DEVICE_SERIAL")
BOOT_B = "/dev/block/by-name/boot_b"

TAG = sys.argv[1]
IMG = Path(sys.argv[2])
WIN_SEC = int(sys.argv[3]) if len(sys.argv) > 3 else 120

done_file = T / f"_g1_run_{TAG}.done.json"
if done_file.exists():
    done_file.unlink()
for f in (T / "_opd_log_tail_pull.bin", T / "opd_log_latest.txt"):
    if f.exists():
        f.unlink()


def adb_shell(cmd, timeout=20):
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


# 1. Patch switch_misc_to_b_via_adb in unixnu_shell.py: _b tries 7 -> 1 (idempotent)
us_py = T / "unixnu_shell.py"
us_s = us_py.read_text(encoding="utf-8")
if not (T / "unixnu_shell.py.bak_tries1").exists():
    (T / "unixnu_shell.py.bak_tries1").write_text(us_s, encoding="utf-8")
if "bc[14] = 0x1F" not in us_s:
    assert us_s.count("bc[14] = 0x7F") == 1
    us_s = us_s.replace("bc[14] = 0x7F", "bc[14] = 0x1F")
    us_s = us_s.replace("vb[14] == 0x7F", "vb[14] == 0x1F")
    assert us_s.count("vb[14] == 0x1F") == 1
    us_py.write_text(us_s, encoding="utf-8")
    print("patched switch_misc_to_b_via_adb bc[14]=0x1F (tries=1)", flush=True)

# 2. Wait for ColorOS _a root adb up to 180s
t0 = time.time()
st = {}
while time.time() - t0 < 180:
    st = adb_root_state()
    if st.get("uid") == "0" and st.get("slot") == "_a" and st.get("boot_completed") == "1":
        break
    time.sleep(5)
print("PRE_STATE:", st, f"(waited {time.time()-t0:.1f}s)", flush=True)
if st.get("uid") != "0" or st.get("slot") != "_a" or st.get("boot_completed") != "1":
    done_file.write_text(json.dumps({"ok": False, "reason": "pre_state", "pre": st}))
    sys.exit(2)

# 3. Push image and dd into boot_b (first 9980 pages only; cmd slot at page 16256, log at 16320 untouched)
data = IMG.read_bytes()
img_sha = hashlib.sha256(data).hexdigest()
assert len(data) % 4096 == 0
npages = len(data) // 4096
print(f"IMAGE: {IMG} size={len(data)} pages={npages} sha256={img_sha}", flush=True)
tdev = "/data/local/tmp/.opd_boot_b_dd.img"
p = subprocess.run([str(ADB), "-s", SERIAL, "push", str(IMG), tdev], capture_output=True, text=True, timeout=90)
assert p.returncode == 0, f"push failed {p.stdout} {p.stderr}"
rc, out = adb_shell(f"dd if={tdev} of={BOOT_B} bs=4096 count={npages} conv=fsync 2>&1; sync", timeout=60)
print("dd boot_b rc=", rc, "out=", out.strip()[-200:], flush=True)
assert rc == 0
rc, sum_out = adb_shell(f"dd if={BOOT_B} bs=4096 count={npages} 2>/dev/null | sha256sum", timeout=60)
part_sha = sum_out.split()[0].strip() if sum_out else ""
adb_shell(f"rm -f {tdev}", timeout=10)
print(f"boot_b sha256 readback={part_sha} match={part_sha == img_sha}", flush=True)
if part_sha != img_sha:
    done_file.write_text(json.dumps({"ok": False, "reason": "boot_b_sha_mismatch", "part_sha": part_sha}))
    sys.exit(3)

# 4. Run standard unixnu_shell.py launchd flow WITHOUT --flash-image (uses misc sector0 dd with tries=1 + normal reboot)
cmd = [sys.executable, "-u", str(T / "unixnu_shell.py"), "--launchd", "--timeout", str(WIN_SEC), "--cycle-timeout", str(WIN_SEC + 300)]
print("CMD:", " ".join(cmd), flush=True)
t1 = time.time()
r = subprocess.run(cmd, cwd=str(T))
el = time.time() - t1
print(f"UNIXNU_SHELL_EXITED rc={r.returncode} wall={el:.1f}s", flush=True)

res = {"rc": r.returncode, "wall_s": el, "image_sha256": img_sha, "tag": TAG, "win_sec": WIN_SEC}
pull_src = T / "_opd_log_tail_pull.bin"
log_src = T / "opd_log_latest.txt"
if not pull_src.exists():
    pst = adb_root_state()
    print("FALLBACK PULL CHECK post state:", pst, flush=True)
    if pst.get("uid") == "0" and pst.get("slot") == "_a":
        rc, so = adb_shell(f"blockdev --getsize64 {BOOT_B}")
        psz = int(so.splitlines()[-1].strip())
        skip = psz // 4096 - 64
        tmp_dev = "/data/local/tmp/.g1_fb_tail.bin"
        adb_shell(f"dd if={BOOT_B} of={tmp_dev} bs=4096 skip={skip} count=64 2>/dev/null && chmod 0644 {tmp_dev}", timeout=30)
        subprocess.run([str(ADB), "-s", SERIAL, "pull", tmp_dev, str(pull_src)], capture_output=True, timeout=30)
        adb_shell(f"rm -f {tmp_dev}", timeout=10)

if pull_src.exists():
    pb = pull_src.read_bytes()
    (T / f"_pull_{TAG}.bin").write_bytes(pb)
    res["pull_size"] = len(pb)
    if len(pb) == 262144 and pb[:8] == b"OPDLOG01":
        seq, n, csum, part_b = struct.unpack_from("<IIII", pb, 8)
        body = pb[4096:4096 + min(n, 262144 - 4096)]
        res["opdlog_seq"] = seq
        res["opdlog_n"] = n
        res["opdlog_checksum_ok"] = (sum(body) & 0xFFFFFFFF) == csum
        (T / f"log_{TAG}.txt").write_text(body.decode("utf-8", "replace"), encoding="utf-8")
    elif log_src.exists():
        (T / f"log_{TAG}.txt").write_bytes(log_src.read_bytes())

res["post_state"] = adb_root_state()
res["ok"] = res.get("pull_size") == 262144
done_file.write_text(json.dumps(res, indent=2))
print("G1_RUN_DONE", json.dumps(res), flush=True)
