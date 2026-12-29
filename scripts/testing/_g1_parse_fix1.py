#!/usr/bin/env python3
import os  # added for portable OPD_WORKSPACE/OPD_SERIAL env configuration
"""G1 fix1 parser: OPDG1M01 S60 summary + existing S60/S61/log analysis + page-62 panic evidence."""
import struct, subprocess, sys
from pathlib import Path

T = Path(r"<LOCAL_WORKSPACE>\tools")
tag = sys.argv[1] if len(sys.argv) > 1 else "sec157_g1_fix1"

raw = (T / f"_pull_{tag}.bin").read_bytes()
print(f"=== OPDG1M01 SUMMARY {tag} (pull {len(raw)} B, hdr {raw[:8]}) ===")
p60 = raw[60 * 4096:61 * 4096]
p62 = raw[62 * 4096:63 * 4096]

nowp, frq, mon_hb, arm, lb_total, tcb_hb, src, s60_ok = struct.unpack_from("<8Q", p60, 16)
print(f"S60: now={nowp/frq:.3f}s arm={arm/frq:.3f}s window_el={(nowp-arm)/frq:.3f}s mon_hb={mon_hb} tcb_hb={tcb_hb} s60_ok={s60_ok}")

if p60[1536:1544] == b"OPDG1M01":
    w = struct.unpack_from("<64Q", p60, 1536)
    print(f"OPDG1M01 OK: tick={w[1]} window_el={w[5]/1000.0:.3f}s max_mon_gap_ms={w[6]}")
    by_aff = {}
    for c in range(8):
        mp = w[7 + c]
        aff = (mp >> 8) & 7 if mp else c
        by_aff[aff] = {
            "max_irq_ms": w[15 + c], "irq_ep": w[23 + c],
            "max_cs_ms": w[31 + c], "cs_ep": w[39 + c],
            "ibox_ts": w[47 + c], "mpidr": mp,
        }
    print("cpu | mpidr     | max_irq_ms | irq_ep(>0.5s) | max_cs_ms | cs_ep(>0.5s)")
    for aff in sorted(by_aff):
        d = by_aff[aff]
        print(f" {aff}  | {d['mpidr']:#09x} | {d['max_irq_ms']:10d} | {d['irq_ep']:13d} | {d['max_cs_ms']:9d} | {d['cs_ep']:11d}")
    all_affs = sorted(by_aff.keys())
    print(f"distinct CPUs present: {all_affs} (count={len(all_affs)})")

    ld_first, ld_ticks, ld_pid, ld_last = w[55], w[56], w[57], w[58]
    ws_first, ws_ticks, ws_pid, ws_last, ws_miss = w[59], w[60], w[61], w[62], w[63]
    print(f"launchd: first_el={ld_first}ms alive_ticks={ld_ticks} last_pid={ld_pid} last_alive_el={ld_last}ms")
    print(f"WindowServer: first_el={ws_first}ms alive_ticks={ws_ticks} last_pid={ws_pid} last_alive_el={ws_last}ms miss_after_seen_ticks={ws_miss}")

    irq_ep_total = sum(by_aff[a]["irq_ep"] for a in by_aff)
    irq_max_ms = max(by_aff[a]["max_irq_ms"] for a in by_aff)
    cs_ep_total = sum(by_aff[a]["cs_ep"] for a in by_aff)
    cs_max_ms = max(by_aff[a]["max_cs_ms"] for a in by_aff)
    print("\n--- G1 hard-criteria check (from S60 final tick, verify window end in log below) ---")
    print(f"[{'PASS' if len(all_affs) == 8 else 'FAIL'}] 8 distinct CPU cores present ({len(all_affs)}/8)")
    print(f"[{'PASS' if irq_ep_total == 0 and irq_max_ms < 500 else 'FAIL'}] IRQ stall >0.5s: episodes={irq_ep_total}, max_irq_ms={irq_max_ms}")
    print(f"[{'PASS' if cs_ep_total == 0 and cs_max_ms < 500 else 'INFO'}] CS stall >0.5s: episodes={cs_ep_total}, max_cs_ms={cs_max_ms}")
    print(f"[{'PASS' if ld_pid == 1 and ld_ticks > 0 else 'FAIL'}] launchd alive at final S60 tick (pid={ld_pid}, alive_ticks={ld_ticks})")
    ws_ok = (ws_pid != 0 and ws_first > 0 and ws_miss == 0)
    print(f"[{'PASS' if ws_ok else 'FAIL'}] WindowServer exec & alive to final S60 tick (last_pid={ws_pid}, first_el={ws_first}ms, miss_ticks={ws_miss})")
else:
    print("OPDG1M01 NOT FOUND at S60+1536 (older image or not yet written). head:", p60[1536:1552])

print("\n=== EXISTING _g0_analyze_s60_s61.py ===")
r = subprocess.run([sys.executable, str(T / "_g0_analyze_s60_s61.py"), str(T / f"_pull_{tag}.bin")],
                   capture_output=True, text=True, encoding="utf-8", errors="replace")
sys.stdout.buffer.write(r.stdout.encode("utf-8", "replace"))
if r.returncode != 0:
    sys.stdout.buffer.write(r.stderr.encode("utf-8", "replace"))

if p62[:8] == b"OPDPEV02":
    print("\n=== PAGE 62 OPDPEV02 PRESENT -> running _g1_parse_diag4.py ===", flush=True)
    nm = sys.argv[2] if len(sys.argv) > 2 else "_g1_fix1_km.nm"
    km = sys.argv[3] if len(sys.argv) > 3 else "k_payload_g1_fix1.macho"
    r2 = subprocess.run([sys.executable, str(T / "_g1_parse_diag4.py"), tag, nm, km], capture_output=True, text=True, encoding="utf-8", errors="replace")
    sys.stdout.buffer.write(r2.stdout.encode("utf-8", "replace"))
    if r2.returncode != 0:
        sys.stdout.buffer.write(r2.stderr.encode("utf-8", "replace"))
else:
    print("\nPage 62 OPDPEV02: not present (magic:", p62[:8], ")")
