#!/usr/bin/env python3
import os  # added for portable OPD_WORKSPACE/OPD_SERIAL env configuration
"""PC <-> UniXNU camera-free remote shell client (no user interaction / no photos).

Flow:
1) From ColorOS _a root adb (installed via patched init_boot_a), write OPDCMD01 script into boot_b command slot.
2) Reboot via fastbootd -> set_active b -> boot_b (UniXNU WP62).
3) UniXNU reads OPDCMD01, runs /bin/sh -c script, writes OPDLOG01 log (incl. OPD_SHCLEAN clean stdout) into boot_b tail,
   marks command consumed, RGU resets; A/B rollback boots ColorOS _a back.
4) PC waits for ColorOS _a root adb, pulls boot_b tail OPDLOG01, prints clean stdout + matching lines.

Usage:
  python tools/unixnu_shell.py "uname -a; ls /"
  python tools/unixnu_shell.py --file myscript.sh
  python tools/unixnu_shell.py --flash-image tools/boot-p0-wpfix62.img "initial test"  (flashes boot_b first time)
"""
import argparse
import datetime
import struct
import subprocess
import sys
import time
import zlib
from pathlib import Path

ROOT = Path(os.environ.get("OPD_WORKSPACE", "."))
PY = sys.executable
ADB = str(ROOT / "tools/platform-tools/adb.exe")
FB = str(ROOT / "tools/platform-tools/fastboot.exe")
SERIAL = os.environ.get("OPD_SERIAL", "YOUR_DEVICE_SERIAL")
BY_NAME = "/dev/block/by-name/boot_b"
TAIL_BYTES = 256 * 1024
STAGE_BYTES = 262144


def log(msg):
    print(f"[{datetime.datetime.now().strftime('%H:%M:%S.%f')[:-3]}] {msg}", flush=True)


def run_cap(cmd, timeout=15):
    p = subprocess.run(cmd, capture_output=True, timeout=timeout)
    return p.returncode, p.stdout, p.stderr


def adb_shell(cmd, timeout=15):
    rc, out, err = run_cap([ADB, "-s", SERIAL, "shell", cmd], timeout=timeout)
    return rc, out.decode("utf-8", "replace").strip(), err.decode("utf-8", "replace").strip()


def adb_root_ready():
    rc, out, _ = run_cap([ADB, "-s", SERIAL, "get-state"], timeout=6)
    if rc != 0 or out.decode("utf-8", "replace").strip() != "device":
        return False
    rc, so, _ = adb_shell("id -u; getprop ro.boot.slot_suffix", timeout=8)
    vals = [v.strip() for v in so.replace("\r", "").split("\n") if v.strip()]
    return rc == 0 and len(vals) >= 2 and vals[0] == "0" and vals[1] == "_a"


def get_part_size():
    rc, so, se = adb_shell(f"blockdev --getsize64 {BY_NAME}", timeout=10)
    for line in reversed(so.splitlines()):
        if line.strip().isdigit():
            return int(line.strip())
    raise RuntimeError(f"cannot read {BY_NAME} size: rc={rc} out={so!r} err={se!r}")


def write_cmd_slot(script: bytes, flags: int, timeout_sec: int, seq: int):
    assert len(script) > 0 and len(script) <= 245000
    csum = sum(script) & 0xFFFFFFFF
    st = bytearray(STAGE_BYTES)
    st[:8] = b"OPDCMD01"
    struct.pack_into("<IIIIII", st, 8, seq, len(script), csum, flags, timeout_sec, 0)
    st[4096:4096 + len(script)] = script

    part_sz = get_part_size()
    total_4k = part_sz // 4096
    seek = total_4k - 128
    assert seek > 11000, f"command slot seek {seek} too close to image body"

    host_tmp = ROOT / "tools/_cmd_slot.bin"
    host_tmp.write_bytes(bytes(st))
    dev_tmp = "/data/local/tmp/.opd_cmd_stage.bin"
    rc, out, err = run_cap([ADB, "-s", SERIAL, "push", str(host_tmp), dev_tmp], timeout=30)
    if rc != 0:
        raise RuntimeError(f"adb push failed: {out!r} {err!r}")
    cmd = f"dd if={dev_tmp} of={BY_NAME} bs=4096 seek={seek} count=64 conv=fsync 2>/dev/null; rm -f {dev_tmp}"
    rc, so, se = adb_shell(cmd, timeout=30)
    if rc != 0:
        raise RuntimeError(f"dd write cmd slot failed rc={rc}: {so} {se}")

    # Read back first 2 blocks (8 KiB covers header + start of text) via temp file (binary-safe on Windows)
    vtmp_dev = "/data/local/tmp/.opd_cmd_vfy.bin"
    vtmp_host = ROOT / "tools/_cmd_slot_vfy.bin"
    adb_shell(f"dd if={BY_NAME} of={vtmp_dev} bs=4096 skip={seek} count=2 2>/dev/null && chmod 0644 {vtmp_dev}", timeout=20)
    vrc, vout, verr = run_cap([ADB, "-s", SERIAL, "pull", vtmp_dev, str(vtmp_host)], timeout=20)
    adb_shell(f"rm -f {vtmp_dev}", timeout=10)
    vb = vtmp_host.read_bytes() if (vrc == 0 and vtmp_host.exists()) else b""
    if len(vb) == 8192 and vb[:8] == b"OPDCMD01":
        rseq, rlen, rcsum, rflags, rtout, rdseq = struct.unpack_from("<IIIIII", vb, 8)
        assert (rseq, rlen, rcsum, rflags, rtout) == (seq, len(script), csum, flags, timeout_sec), "readback header mismatch"
        assert vb[4096:4096 + min(len(script), 4096)] == script[:min(len(script), 4096)], "readback body mismatch"
        log(f"cmd slot verified on flash: seek={seek} seq={seq} len={len(script)} flags={flags} timeout={timeout_sec}")
    else:
        raise RuntimeError(f"cmd slot readback failed: pull_rc={vrc} len={len(vb)}; refusing to reboot into unverified cmd")


MISC_BY_NAME = "/dev/block/by-name/misc"


def _pull_misc_sector0() -> bytes:
    tdev = "/data/local/tmp/.opd_misc_s0.bin"
    thost = ROOT / "tools/_misc_s0.bin"
    rc, so, se = adb_shell(f"dd if={MISC_BY_NAME} of={tdev} bs=4096 count=1 2>/dev/null && chmod 0644 {tdev}", timeout=15)
    if rc != 0:
        raise RuntimeError(f"dd read misc s0 failed: {so} {se}")
    rc, out, err = run_cap([ADB, "-s", SERIAL, "pull", tdev, str(thost)], timeout=15)
    adb_shell(f"rm -f {tdev}", timeout=10)
    b = thost.read_bytes() if rc == 0 and thost.exists() else b""
    if len(b) != 4096:
        raise RuntimeError(f"misc sector0 pull bad length {len(b)}")
    return b


def switch_misc_to_b_via_adb() -> bool:
    """Write only misc sector0 with BCAB switched to _b (BCB bytes 0..2047 untouched). Returns True on verified write."""
    try:
        sec = bytearray(_pull_misc_sector0())
        bc = bytearray(sec[0x800:0x820])
        if bc[4:8] != b"BCAB" or bc[8] != 1:
            log(f"BCAB magic/version unexpected: {bc[:12]!r} -> fallback fastbootd")
            return False
        if zlib.crc32(bytes(bc[:28])) != struct.unpack_from("<I", bc, 28)[0]:
            log("BCAB pre CRC mismatch -> fallback fastbootd")
            return False
        bc[0:4] = b"_b\x00\x00"
        bc[12] = 0xFE  # slot _a: priority 14, tries 7, successful_boot 1
        bc[13] = 0x00
        bc[14] = 0x1F  # slot _b: priority 15, tries 7, successful_boot 0
        bc[15] = 0x00
        struct.pack_into("<I", bc, 28, zlib.crc32(bytes(bc[:28])))
        sec[0x800:0x820] = bc

        thost = ROOT / "tools/_misc_s0_to_b.bin"
        thost.write_bytes(bytes(sec))
        tdev = "/data/local/tmp/.opd_misc_s0_to_b.bin"
        rc, out, err = run_cap([ADB, "-s", SERIAL, "push", str(thost), tdev], timeout=15)
        if rc != 0:
            log(f"push misc failed {out!r} -> fallback fastbootd")
            return False
        rc, so, se = adb_shell(f"dd if={tdev} of={MISC_BY_NAME} bs=4096 seek=0 count=1 conv=fsync 2>/dev/null; rm -f {tdev}", timeout=20)
        if rc != 0:
            log(f"dd write misc failed {so} {se} -> fallback fastbootd")
            return False
        vfy = _pull_misc_sector0()
        vb = vfy[0x800:0x820]
        ok = (vb[0:4] == b"_b\x00\x00" and vb[12] == 0xFE and vb[14] == 0x1F and
              zlib.crc32(bytes(vb[:28])) == struct.unpack_from("<I", vb, 28)[0] and vfy[:2048] == bytes(sec[:2048]))
        log(f"misc switch to _b via adb verified={ok}")
        return ok
    except Exception as e:
        log(f"misc switch exception {e} -> fallback fastbootd")
        return False


def enter_fastbootd_set_b_reboot():
    check_fb = run_cap(["tasklist", "/FI", "IMAGENAME eq fastboot.exe"], timeout=10)
    fb_running = b"fastboot.exe" in check_fb[1].lower()
    if fb_running:
        raise RuntimeError("another fastboot.exe process is running; refusing to enter fastbootd concurrently")
    rc, so, _ = adb_shell("getprop sys.boot_completed", timeout=8)
    assert so == "1", f"sys.boot_completed != 1 ({so!r}) before reboot fastboot"
    rc, out, err = run_cap([ADB, "-s", SERIAL, "reboot", "fastboot"], timeout=10)
    log(f"adb reboot fastboot rc={rc}")

    deadline = time.time() + 90
    ok = False
    while time.time() < deadline:
        time.sleep(3)
        _, dso, _ = run_cap([FB, "-s", SERIAL, "devices"], timeout=5)
        if SERIAL in dso.decode("utf-8", "replace"):
            _, _, gse = run_cap([FB, "-s", SERIAL, "getvar", "is-userspace"], timeout=6)
            if b"is-userspace: yes" in gse:
                ok = True
                break
    if not ok:
        raise RuntimeError("fastbootd is-userspace: yes not confirmed within 90s; aborting without set_active")

    rc, so, se = run_cap([FB, "-s", SERIAL, "set_active", "b"], timeout=60)
    log(f"fastboot set_active b rc={rc} {se.decode('utf-8','replace').strip()}")
    if rc != 0:
        raise RuntimeError("set_active b failed; stopping without reboot")
    rc, so, se = run_cap([FB, "-s", SERIAL, "reboot"], timeout=60)
    log(f"fastboot reboot rc={rc}")


def pull_log_tail():
    part_sz = get_part_size()
    skip = part_sz // 4096 - 64
    tmp_dev = "/data/local/tmp/.opd_log_tail.bin"
    tmp_host = ROOT / "tools/_opd_log_tail_pull.bin"
    adb_shell(f"dd if={BY_NAME} of={tmp_dev} bs=4096 skip={skip} count=64 2>/dev/null && chmod 0644 {tmp_dev}", timeout=30)
    rc, out, err = run_cap([ADB, "-s", SERIAL, "pull", tmp_dev, str(tmp_host)], timeout=30)
    adb_shell(f"rm -f {tmp_dev}", timeout=10)
    if rc != 0:
        raise RuntimeError(f"adb pull log tail failed: {out!r} {err!r}")
    raw = tmp_host.read_bytes()
    if len(raw) != TAIL_BYTES or raw[:8] != b"OPDLOG01":
        raise RuntimeError(f"bad OPDLOG01 magic/len len={len(raw)} head={raw[:16]!r}")
    seq, n, csum, part_b = struct.unpack_from("<IIII", raw, 8)
    body = raw[4096:4096 + min(n, TAIL_BYTES - 4096)]
    actual = sum(body) & 0xFFFFFFFF
    text = body.decode("utf-8", "replace")
    return seq, n, csum, actual, text


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("command", nargs="?", help="shell command string to run in UniXNU")
    ap.add_argument("--file", type=str, help="read shell script from file")
    ap.add_argument("--mali", action="store_true", help="also run Mali Phase B (slower)")
    ap.add_argument("--launchd", action="store_true", help="run /sbin/launchd PID1 via command flags bit2 (observation window = --timeout seconds)")
    ap.add_argument("--show-qr", action="store_true", help="show QR screens & holds (slower)")
    ap.add_argument("--timeout", type=int, default=40, help="script backstop timeout seconds (15..900)")
    ap.add_argument("--cycle-timeout", type=int, default=480, help="overall wait for return to ColorOS _a")
    ap.add_argument("--flash-image", type=str, default=None, help="flash this boot_b image via flash_boot_b_only_once.py first")
    args = ap.parse_args()

    if args.file:
        script = Path(args.file).read_bytes()
    elif args.command is not None:
        script = args.command.encode("utf-8")
    elif args.launchd:
        script = b"echo LAUNCHD_MODE_OK"
    else:
        sys.exit("usage: unixnu_shell.py <command> | --file script.sh")

    if args.launchd:
        flags = 4
        if args.command is None and not args.file:
            script = b"echo LAUNCHD_MODE_OK"
    else:
        flags = 0
        if not args.mali:
            flags |= 1
        if not args.show_qr:
            flags |= 2

    # Precheck root adb in ColorOS _a
    if not adb_root_ready():
        sys.exit("ABORT: ColorOS _a root adb not ready (id -u != 0 or slot != _a); nothing written")
    log("root adb verified (uid=0, slot _a)")

    seq_file = ROOT / "tools/.unixnu_shell_seq"
    last_seq = int(seq_file.read_text().strip()) if seq_file.exists() and seq_file.read_text().strip().isdigit() else 100
    if args.launchd and "LAUNCHD_MODE_OK" not in script.decode("utf-8", "ignore"):
        # launchd branch ignores sh script content; pass a tiny marker string for slot checksum validity
        script = b"echo LAUNCHD_MODE_OK"

    seq = last_seq + 1
    seq_file.write_text(str(seq), encoding="utf-8")

    write_cmd_slot(script, flags, args.timeout, seq)

    if args.flash_image:
        img = str(Path(args.flash_image).resolve())
        log(f"flashing boot_b image {img} via strict flasher")
        p = subprocess.run([PY, str(ROOT / "tools/flash_boot_b_only_once.py"), img], timeout=300)
        if p.returncode != 0:
            sys.exit(f"ABORT: boot_b flash failed rc={p.returncode} (command slot was written before flash; re-run without --flash-image to run it)")
        # flash_boot_b_only_once already did set_active b + reboot
    else:
        if switch_misc_to_b_via_adb():
            log("rebooting normally via 'adb reboot' (slot _b preselected via misc, skipping fastbootd)...")
            run_cap([ADB, "-s", SERIAL, "reboot"], timeout=10)
        else:
            enter_fastbootd_set_b_reboot()

    log("waiting for UniXNU command execution -> auto-reset -> ColorOS _a root adb ...")
    t0 = time.time()
    last_print = 0.0
    while time.time() - t0 < args.cycle_timeout:
        el = time.time() - t0
        try:
            if adb_root_ready():
                rc, so, _ = adb_shell("getprop sys.boot_completed", timeout=8)
                if so == "1":
                    log(f"returned to ColorOS _a root adb after {el:.1f}s")
                    break
        except Exception as e:
            pass
        if el - last_print > 15:
            log(f"waiting... elapsed={el:.0f}s")
            last_print = el
        time.sleep(4)
    else:
        sys.exit(f"TIMEOUT waiting for ColorOS _a after {args.cycle_timeout}s; log slot may still be readable later")

    time.sleep(3)
    try:
        lseq, ln, csum, actual, text = pull_log_tail()
    except Exception as e:
        sys.exit(f"failed to pull log tail: {e}")

    latest = ROOT / "tools/opd_log_latest.txt"
    latest.write_text(text, encoding="utf-8")
    arch_dir = ROOT / "reports/opd_logs"
    arch_dir.mkdir(parents=True, exist_ok=True)
    arch = arch_dir / f"remote_seq{lseq}_{datetime.datetime.now().strftime('%Y%m%d_%H%M%S')}.txt"
    arch.write_text(text, encoding="utf-8")

    print(f"=== OPDLOG01 meta: seq={lseq} bytes={ln} checksum_ok={csum == actual} saved={latest} ===")
    if "WP62_REMOTE_BEGIN" in text:
        seg = text.split("WP62_REMOTE_BEGIN", 1)[1]
        seg = seg.split("WP62_REMOTE_END", 1)[0]
        clean_lines = [l for l in seg.splitlines() if not l.startswith("WP52 LOGDUMP") and not l.startswith("CKPT_EXEC")]
        print("=== REMOTE STDOUT BLOCK (logbuf range) ===")
        print("\n".join(clean_lines).strip("\r\n")[:60000])
        print("=== END REMOTE STDOUT BLOCK ===")

    if "=== OPD_SHCLEAN_BEGIN ===" in text:
        clean_part = text.split("=== OPD_SHCLEAN_BEGIN ===", 1)[1].split("=== OPD_SHCLEAN_END ===", 1)[0]
        print("=== CLEAN STDOUT (shclean last <=16KB) ===")
        print(clean_part.strip("\n"))
        print("=== END CLEAN STDOUT ===")

    print("=== KEY LOG LINES ===")
    for line in text.splitlines():
        if any(k in line for k in (
            "WP62", "WP61", "WP60b", "OPD_SH_OK", "WP62_REMOTE_BEGIN", "WP62_REMOTE_END",
            "RMNT", "mtest", "WR_OK", "WR_NO", "MT_RC", "RUN_MTEST", "HELLO_", "CUSTOM_",
            "SH_SCRIPT_DONE", "Mali", "panic", "PANIC", "log-flush", "exec returned",
        )):
            print("  |", line[:250])

    # Warn if the returned log is stale (not from this run)
    if "WP62" not in text and "WP61" not in text:
        print("WARNING: pulled log does not contain WP62/WP61 markers - may be stale from a previous boot!")


if __name__ == "__main__":
    main()
