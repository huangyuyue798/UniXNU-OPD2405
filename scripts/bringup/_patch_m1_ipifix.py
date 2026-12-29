import os  # added for portable OPD_WORKSPACE/OPD_SERIAL env configuration
from pathlib import Path

ROOT = Path(os.environ.get("OPD_WORKSPACE", "."))
A = ROOT / "repos/UniXNU-main/drivers/ArmCpu/ArmCpu.cpp"
K = ROOT / "repos/UniXNU-main/out/opd2405/macos-27.3-26C5035r/opd2405/tree/.cache/xnu-work/bsd/kern/kern_exec.c"

a = A.read_bytes().decode("utf-8").replace("\r\n", "\n")
assert "OPD_ICPENDR_M1_FIX" not in a

# Fix 1: clear ICPENDR on SPI IPI receive BEFORE calling ipi_handler()
old_spi = """    } else if (gSpiIpi && (id & 0xffffff) >= kIpiSpiBase && (id & 0xffffff) < kIpiSpiBase + 8) {
      armcpu_ipi_interrupts = armcpu_ipi_interrupts + 1;"""
new_spi = """    } else if (gSpiIpi && (id & 0xffffff) >= kIpiSpiBase && (id & 0xffffff) < kIpiSpiBase + 8) {
      const uint32_t spiid = static_cast<uint32_t> (id & 0xffffff);
      /* OPD_ICPENDR_M1_FIX: clear software-pended ISPENDR latch at ICPENDR before handling IPI */
      write32 (gDist, 0x280 + (spiid / 32) * 4, 1U << (spiid % 32));
      __asm__ volatile ("dsb sy\\n\\tisb" ::: "memory");
      armcpu_ipi_interrupts = armcpu_ipi_interrupts + 1;"""
assert a.count(old_spi) == 1
a = a.replace(old_spi, new_spi)

# Fix 2: bound drain loop to 64 interrupts per entry (after EOIR, so never skip EOI)
old_eoi = r'''    __asm__ volatile ("msr icc_eoir1_el1, %0\n\tisb" :: "r" (id) : "memory");
  }
}

void ArmCpu::signalCPU'''
new_eoi = r'''    __asm__ volatile ("msr icc_eoir1_el1, %0\n\tisb" :: "r" (id) : "memory");
    if (drained >= 64) { armcpu_irq_phase = 0; break; }
  }
}

void ArmCpu::signalCPU'''
assert a.count(old_eoi) == 1
a = a.replace(old_eoi, new_eoi)

# Fix 3: consistent CPU numbering with IROUTER config (ml_get_cpu_number(aff))
old_send = """  if (gSpiIpi) {
    spiIpiSend (gDist, peer->logicalId & 7);
  } else {"""
new_send = """  if (gSpiIpi) {
    int tcore = ml_get_cpu_number (peer->signalTarget ());
    if (tcore < 0 || tcore >= ARMCPU_SMP_SLOTS) { tcore = static_cast<int> (peer->logicalId & 7); }
    spiIpiSend (gDist, static_cast<uint32_t> (tcore));
  } else {"""
assert a.count(old_send) == 1
a = a.replace(old_send, new_send)

# One-time mapping log via IOLog in configureBootSpiIpis
old_cfg = "{ spiIpiConfigure (dist, static_cast<unsigned> (core), aff); }"
new_cfg = "{ spiIpiConfigure (dist, static_cast<unsigned> (core), aff); IOLog (\"OPD_IPI_MAP aff=0x%x ml_core=%d logicalIdx=%u spi_id=%u\\n\", aff, core, i, kIpiSpiBase + (unsigned)core); }"
assert a.count(old_cfg) == 1
a = a.replace(old_cfg, new_cfg)

A.write_bytes(a.encode("utf-8"))

# ---------------- kern_exec.c slim timer callback + monitor-only sector write + IOSleep(500) ----------------
k = K.read_bytes().decode("utf-8").replace("\r\n", "\n")
c0 = k.index("void opd_sec60_tcall_cb(void *p0 __unused, void *p1 __unused);\n")
c1 = k.index("void opd_sec60_tcall_start(void);", c0)
new_cb = """static volatile uint64_t s_opd_tcb_irq_hits = 0;

void opd_sec60_tcall_cb(void *p0 __unused, void *p1 __unused);
void opd_sec60_tcall_cb(void *p0 __unused, void *p1 __unused)
{
	extern void nanoseconds_to_absolutetime(uint64_t nanoseconds, uint64_t *result);
	extern void clock_get_uptime(uint64_t *result);
	/* Re-arm FIRST on local queue (0x40U), zero UFS I/O or stack walking inside timer IRQ */
	if (s_sec60_tc) {
		uint64_t now_abs = 0, delta = 0;
		clock_get_uptime(&now_abs);
		nanoseconds_to_absolutetime(1000000000ULL, &delta);
		timer_call_enter(s_sec60_tc, now_abs + delta, 0x40U);
	}
	__atomic_fetch_add(&s_opd_tcb_irq_hits, 1ULL, __ATOMIC_RELAXED);
}

"""
k = k[:c0] + new_cb + k[c1:]

# Write pure IRQ counter into sector offset 1480 (free 56B gap before 1536) inside opd_sec60_emit
old_tr_end = "\t\tmemcpy(s_sec60_buf + 1216, tr, 64);\n\t}"
assert k.count(old_tr_end) == 1
k = k.replace(old_tr_end, "\t\tmemcpy(s_sec60_buf + 1216, tr, 64);\n\t\t{ uint64_t hh[5] = { __atomic_load_n(&s_opd_tcb_irq_hits, __ATOMIC_RELAXED), 0, 0, 0, 0 }; memcpy(s_sec60_buf + 1480, hh, sizeof(hh)); }\n\t}")

# Restore IOSleep(500) in monitor loop
old_sp = "\t\t\t{ uint64_t _t0 = opd_sh_pcnt(); while (opd_sh_pcnt() - _t0 < 6500000ULL) { __asm__ volatile(\"nop\"); } }"
assert k.count(old_sp) == 1
k = k.replace(old_sp, "\t\t\tIOSleep(500);")

K.write_bytes(k.encode("utf-8"))
print("M1_IPIFIX_PATCH_OK")
