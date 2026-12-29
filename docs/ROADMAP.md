# OPD2405 Gated Roadmap Summary (G0–G5)

Original authoritative Chinese roadmap: [`ROADMAP_MASTER.zh-CN.md`](ROADMAP_MASTER.zh-CN.md) (`ROADMAP_MASTER_2026-12-28.md`).

**Overriding rules**
1. Strict gate order `G0 → G1 (M1) → G2 (M2) → G3 → G4 → G5`. Never write or test downstream-gate code before the previous gate passes all hard criteria.
2. **Regression = immediate rollback** to the last clean image of the regressed gate (never build higher floors on a broken foundation).
3. **Multi-core always (`smp=1`)**: `cpus=1` and reduced-core boot arguments are forbidden at every stage.
4. Change **one falsifiable variable per run**; revert immediately if ineffective.
5. Keep the main route stable; route changes require local data evidence and user approval.
6. Do not rely on PSCI `smc` / RGU reset alone as a safety net. Pre-arm `misc->_a` (`WP64 PRE-ARM`) and monitor with host-side timeouts so power-cycling always lands in ColorOS `_a`.
7. Honest reporting: state (1) current/previous gate metrics, (2) confirmed root causes vs unverified hypotheses, (3) the single next change. Never call kernel-drawn output a desktop, or a manual reboot an automatic reset.
8. Boot-arg red lines: keep `sandbox_enforce=0` and `exec-stand-in=/private/apfs_noop`; **never** pass `cs_enforcement_disable` (triggers AMFI panic); no `touch-edge-hook` before touch is validated.

| Gate | Hard acceptance criteria | Status |
|---|---|---|
| **G0** — Measurement & safe baseline | Clean WP141 image (no `cpus=`, no `opd-ws-swcomp`, no touch args); reproduces multi-core behavior with fresh S61 evidence; returns safely to ColorOS `_a` (`uid=0`, `boot_completed=1`). | **PASS** (`sec151`, `sec152`) |
| **G1 (M1)** — 8-core SMP stability | 8 cores online; after stabilization, **2 consecutive** 90–120 s runs with 0 IRQ/CS stalls > 0.5 s; `launchd` alive throughout; `WindowServer` exec'd and alive at window end; `WP72 LAUNCHD window end` printed and logs persisted; automatic return to ColorOS `_a`. | **PASS** (`sec158_g1_fix2`, `sec159_g1_fix2` on `boot-p0-g1-fix2.img`) |
| **G2 (M2)** — Software composition loop | (1) 2 consecutive multi-core runs with 8-core zero-drop, `launchd` and `WindowServer` alive; (2) `g_m2_diag` proves `WaitMetal` patch executed on real device and read-back matches, software-composition switch `sw` (`g[11]`) active; (3) WindowServer passes `WaitMetal` and `native_legacy_swapstat` frame/swap counters increase monotonically. No forced GOP switch before G2. | **IN PROGRESS (all 3 unmet)** |
| **G3** — Real desktop on internal panel | Real WindowServer-drawn UI visible on the panel (not console/static kernel art); screen refreshes as WindowServer submits frames (`swaps_accepted` rises with visible changes); 8-core stable for ≥10 minutes without freezes or black-screen fallback. | Not started |
| **G4** — Internal touch input | Touch reports increment with real finger events; events enter macOS HID and are consumed by WindowServer; tapping/sliding desktop icons/controls produces correctly positioned UI response (center and corners); ≥5 min continuous touch with no IRQ storm, core drop, or freeze. | Not started |
| **G5** — Persistence & soak | Verified kernel image and `unixnu.toml` persisted; clean ColorOS ↔ macOS switching story; ≥10 cold-boot cycles into desktop + touch with healthy `/data`; optional peripherals (audio, charging, Wi-Fi/BT) only after explicit approval. | Not started |
