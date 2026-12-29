import os  # added for portable OPD_WORKSPACE/OPD_SERIAL env configuration
from pathlib import Path

BK = Path('/work/tools/g1_wp141_clean_backup')
W = Path('/work/repos/UniXNU-main/out/opd2405/macos-27.3-26C5035r/opd2405/tree/.cache/xnu-work')

src = (BK / 'kern_exec.c.swcomp66').read_text()

for rel, bkname in [
    ('osfmk/ipc/mach_msg.c', 'mach_msg.c.orig'),
    ('bsd/kern/kern_event.c', 'kern_event.c.d31_orig'),
]:
    p = W / rel
    if p.exists():
        p.write_text((BK / bkname).read_text())
        print('restored clean', p)

kxxx_p = W / 'bsd/kern/kern_xxx.c'
kxxx_bk = BK / 'kern_xxx.c.orig'
kx = kxxx_bk.read_text()
anchor_kx = '	if (uap->opt & RB_PANIC && uap->msg != USER_ADDR_NULL) {'
assert kx.count(anchor_kx) == 1
guard_kx = '''	if ((uap->opt & RB_PANIC) != 0) {
		extern volatile unsigned int g_opd_cmd_flags;
		if ((g_opd_cmd_flags & 4U) && p && p->p_comm &&
		    strcmp(p->p_comm, "opendirectoryd") == 0) {
			char omsg[160] = {0};
			if (uap->msg != USER_ADDR_NULL) {
				size_t oml = 0;
				if (copyinstr(uap->msg, omsg, sizeof(omsg), &oml) != 0) omsg[0] = '\\0';
			}
			printf("OPD_RB_PANIC_BLOCK pid=%d opt=%x msg=%s\\n", (int)proc_getpid(p), (unsigned)uap->opt, omsg);
			return EPERM;
		}
	}

''' + anchor_kx
kx = kx.replace(anchor_kx, guard_kx)
kxxx_p.write_text(kx)

vs_p = W / 'bsd/vfs/vfs_syscalls.c'
vs = (BK / 'vfs_syscalls.c.unixnu_orig').read_text()
anchor_vs = 'int needsrealdev = 0;'
assert vs.count(anchor_vs) == 1
guard_vs = '''	/* UniXNU: hide installer-only marker files from opendirectoryd so it does not enter base-system mode */
	{
		proc_t cproc = vfs_context_proc(ctx);
		if (segflg == UIO_USERSPACE && path && cproc && cproc->p_comm &&
		    strcmp(cproc->p_comm, "opendirectoryd") == 0) {
			char mpath[64];
			size_t mlen = 0;
			if (copyinstr(path, mpath, sizeof(mpath), &mlen) == 0) {
				if (strcmp(mpath, "/etc/rc.cdrom") == 0 ||
				    strcmp(mpath, "/System/Installation") == 0 ||
				    strcmp(mpath, "/private/etc/rc.cdrom") == 0) {
					static int s_opd_bshide_n = 0;
					if (s_opd_bshide_n < 8) {
						s_opd_bshide_n++;
						printf("OPD_BSHIDE n=%d path=%s ret=ENOENT\\n", s_opd_bshide_n, mpath);
					}
					return ENOENT;
				}
			}
		}
	}
''' + '\t' + anchor_vs
vs = vs.replace(anchor_vs, guard_vs)
vs_p.write_text(vs)

c_code = r'''
/* === OPD_D88_BEGIN === */
static uint64_t opd_d88_fmtpc(uint64_t a, uint64_t od_slide)
{
	a &= 0x0000ffffffffffffULL;
	if (od_slide && a >= od_slide + 0x100000000ULL && a < od_slide + 0x100c00000ULL)
		return a - od_slide;
	return a;
}

static void opd_d88_thread(void *arg __unused, wait_result_t wr __unused)
{
	extern void IOSleep(unsigned int);
	extern thread_t get_machthread(struct uthread *);
	extern kern_return_t machine_thread_get_state(thread_t, thread_flavor_t, thread_state_t, mach_msg_type_number_t *);

	uint64_t cached_slide = 0;
	int cached_pid = -1;
	int s_idx = 0;

	/* Only increment s_idx when OD is actually found and sampled */
	for (int loop = 0; loop < 4000 && s_idx < 200; ++loop) {
		proc_t op = NULL;
		for (int q = 1; q <= 900; ++q) {
			proc_t p = proc_find(q);
			if (!p) continue;
			if (p->p_stat == SZOMB) { proc_rele(p); continue; }
			if (p->p_comm && strcmp(p->p_comm, "opendirectoryd") == 0) { op = p; break; }
			proc_rele(p);
		}
		if (!op) { IOSleep(250); continue; }

		int pid = (int)op->p_pid;
		if (pid != cached_pid) { cached_pid = pid; cached_slide = 0; }

		vm_map_t map = get_task_map_reference(proc_task(op));
		if (!map) { proc_rele(op); IOSleep(250); continue; }
		if (!cached_slide) {
			uint64_t mwords[20] = {0};
			uint64_t mpaddr = (uint64_t)(uintptr_t)map;
			if (opd_d6_kread_safe(mpaddr, mwords, 16) >= 2) {
				for (int h = 0; h < 12 && !cached_slide; ++h) {
					uint64_t first = opd_d40_dec_any(mwords[h]);
					if (first < 0xffff000000000000ULL || first == mpaddr) continue;
					uint64_t ent = first, prev_start = 0;
					int valid = 1;
					for (int e = 0; e < 3; ++e) {
						uint64_t ew[3] = {0};
						if (opd_d6_kread_safe(ent, ew, 3) < 3) { valid = 0; break; }
						uint64_t vs = ew[2];
						if (vs >= 0x800000000000ULL || (e > 0 && vs <= prev_start)) { valid = 0; break; }
						prev_start = vs;
						ent = opd_d40_dec_any(ew[0]);
						if (ent == first) break;
					}
					if (!valid) continue;
					ent = first;
					uint64_t head_entry = first;
					for (int e = 0; e < 400; ++e) {
						uint64_t ew[3] = {0};
						if (opd_d6_kread_safe(ent, ew, 3) < 3) break;
						uint64_t vs = ew[2];
						if (vs >= 0x1000ULL && vs < 0x800000000000ULL && (vs & 0xfffULL) == 0) {
							uint32_t mh[2] = {0};
							if (opd_m2_read_user(map, vs, mh, 8) && mh[0] == 0xfeedfacfU) {
								uint32_t mb[2] = {0};
								if (cached_slide == 0 && opd_m2_read_user(map, vs + 0x4726cULL, mb, 8) &&
								    mb[0] == 0xd503237fU && mb[1] == 0xd105c3ffU) {
									cached_slide = vs - 0x100000000ULL;
								}
							}
						}
						uint64_t nxt = opd_d40_dec_any(ew[0]);
						if (nxt < 0xffff000000000000ULL || nxt == head_entry || nxt == ent) break;
						ent = nxt;
					}
				}
			}
		}

		uint32_t stg[2] = {0}, bsys[2] = {0};
		if (cached_slide) {
			opd_m2_read_user(map, 0x100093f00ULL + cached_slide, stg, 8);
			opd_m2_read_user(map, 0x10009417cULL + cached_slide, bsys, 8);
		}
		s_idx++;
		printf("OPD_D88S s=%d loop=%d pid=%d stg=%u bs=%u sl=%llx\n",
		    s_idx, loop, pid, stg[0], bsys[0], (unsigned long long)cached_slide);

		/* Kernel pointers are plain (no top-byte mask!). p_uthlist at +144, tqe_next at +280, uu_wmesg at +384 */
		uint64_t paddr = (uint64_t)(uintptr_t)op;
		uint64_t uth = 0;
		if (opd_d6_kread_safe(paddr + 144ULL, &uth, 1) < 1) uth = 0;
		if (uth < 0xffff000000000000ULL) uth = 0;
		int cnt_th = 0;
		for (int u = 0; u < 24 && uth != 0; ++u) {
			void *th = get_machthread((struct uthread *)(uintptr_t)uth);
			arm_thread_state64_t ts;
			memset(&ts, 0, sizeof(ts));
			mach_msg_type_number_t tsc = ARM_THREAD_STATE64_COUNT;
			kern_return_t kr = KERN_FAILURE;
			if (th && (uint64_t)(uintptr_t)th >= 0xffff000000000000ULL) {
				kr = machine_thread_get_state(th, ARM_THREAD_STATE64, (thread_state_t)&ts, &tsc);
			}
			uint64_t stk[4] = {0, 0, 0, 0};
			if (kr == KERN_SUCCESS && ts.sp) opd_m2_read_user(map, ts.sp, (uint32_t *)stk, 32);
			char wms[18] = {0};
			uint64_t wmp = 0;
			if (opd_d6_kread_safe(uth + 384ULL, &wmp, 1) >= 1 && wmp >= 0xffff000000000000ULL) {
				uint64_t wmw[2] = {0};
				if (opd_d6_kread_safe(wmp, wmw, 2) >= 1) memcpy(wms, wmw, 16);
			}
			printf("OPD_D88T s=%d u=%d pc=%llx lr=%llx sp=%llx k0=%llx k1=%llx wm=%s\n",
			    s_idx, u,
			    (unsigned long long)(kr == KERN_SUCCESS ? opd_d88_fmtpc(ts.pc, cached_slide) : 0),
			    (unsigned long long)(kr == KERN_SUCCESS ? opd_d88_fmtpc(ts.lr, cached_slide) : 0),
			    (unsigned long long)(kr == KERN_SUCCESS ? (ts.sp & 0x0000ffffffffffffULL) : 0),
			    (unsigned long long)opd_d88_fmtpc(stk[0], cached_slide),
			    (unsigned long long)opd_d88_fmtpc(stk[1], cached_slide), wms);
			cnt_th++;
			uint64_t nu = 0;
			if (opd_d6_kread_safe(uth + 280ULL, &nu, 1) < 1) break;
			if (nu < 0xffff000000000000ULL || nu == uth) break;
			uth = nu;
		}
		printf("OPD_D88END s=%d nth=%d\n", s_idx, cnt_th);

		vm_map_deallocate(map);
		proc_rele(op);
		IOSleep((stg[0] >= 6 && stg[0] < 10) ? 400 : 900);
	}
	printf("OPD_D88DONE samples=%d\n", s_idx);
}
/* === OPD_D88_END === */

'''

fwd = 'static void opd_d57_probe(int iter);'
assert src.count(fwd) == 1
src = src.replace(fwd, fwd + '\nstatic void opd_d88_thread(void *arg, wait_result_t wr);')

marker = 'static void opd_d43_probe(int iter)\n{'
assert src.count(marker) == 1
src = src.replace(marker, c_code + marker)

hook = 'if (iter == 85 || iter == 125) opd_d57_probe(iter);'
assert src.count(hook) == 1
start_code = '''if (iter == 0) {
			thread_t d88th = NULL;
			extern kern_return_t kernel_thread_start(thread_continue_t, void *, thread_t *);
			kern_return_t kr88 = kernel_thread_start((thread_continue_t)opd_d88_thread, NULL, &d88th);
			printf("OPD_D88START kr=%x\\n", kr88);
		}
		'''
src = src.replace(hook, start_code + hook)

p = W / 'bsd/kern/kern_exec.c'
p.write_text(src)
(BK / 'kern_exec.c.swcomp98').write_text(src)
print('WROTE kern_exec.c.swcomp98 len', len(src), 'OPD_D88_BEGIN' in src)
