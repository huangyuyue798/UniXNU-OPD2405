import os  # added for portable OPD_WORKSPACE/OPD_SERIAL env configuration
import hashlib, shutil, re, ast, sys

P = "/work/repos/UniXNU-main/out/opd2405/macos-27.3-26C5035r/opd2405/tree/.cache/xnu-work/bsd/kern/kern_exec.c"
BAK_DIR = "/work/tools/g1_wp141_clean_backup"
BAK_FIX1 = BAK_DIR + "/kern_exec.c.fix1"

raw = open(P, "rb").read()
sha = hashlib.sha256(raw).hexdigest()
print("before sha256:", sha)
assert sha == "3dc56fed2aabf89b5239400287d71a6106916a23008ad496b61dc926415c2c8e", "unexpected kern_exec.c sha"

if not os.path.exists(BAK_FIX1) if False else True:
    import os
    os.makedirs(BAK_DIR, exist_ok=True)
    if not os.path.exists(BAK_FIX1):
        shutil.copyfile(P, BAK_FIX1)
        print("backed up fix1 kern_exec.c to", BAK_FIX1)

s = raw.decode("utf-8")

# 1. p2_disk tail: seed /etc/rc.cdrom and /private/opd_sys_inst/Installation on RAM Data volume
old1 = r'\t\t"echo OPD_DSLOCAL_DONE; fi; ";'
# check actual line content
m1 = re.search(r'^.*"echo OPD_DSLOCAL_DONE; fi; ".*$', s, flags=re.M)
assert m1 is not None, "cannot find OPD_DSLOCAL_DONE line"
print("orig line1:", repr(m1.group(0)))
line1 = m1.group(0)
assert line1.strip() == r'"echo OPD_DSLOCAL_DONE; fi; ";', "unexpected line1 format"
indent = line1[:len(line1) - len(line1.lstrip())]
new1 = line1[:line1.rfind(";") + 1] + "\n" + indent + r'"/bin/mkdir -p /private/etc /private/opd_sys_inst/Installation 2>/dev/null; /usr/bin/touch /private/etc/rc.cdrom 2>&1; echo OPD_INST_SEED_RC=$?; ";'
# fix: line1 ends with `";` so line1[:rfind(';')+1] is `..."echo OPD_DSLOCAL_DONE; fi; ";`? Let's construct cleanly:
new1 = indent + '"echo OPD_DSLOCAL_DONE; fi; "\n' + indent + r'"/bin/mkdir -p /private/etc /private/opd_sys_inst/Installation 2>/dev/null; /usr/bin/touch /private/etc/rc.cdrom 2>&1; echo OPD_INST_SEED_RC=$?; ";'
assert s.count(line1) == 1, "line1 count != 1"
s = s.replace(line1, new1, 1)

# 2. guiPrep verification after sleep 2
old2 = r'/usr/bin/caffeinate -dimsu -t 180 >/dev/null 2>&1 & echo OPD_GUI_PREP_GO_; /bin/sleep 2; fi; "'
new2 = r'/usr/bin/caffeinate -dimsu -t 180 >/dev/null 2>&1 & echo OPD_GUI_PREP_GO_; /bin/sleep 2; /bin/ls -ld /etc/rc.cdrom /System/Installation /System/Library/Templates 2>&1; echo OPD_INST_VERIFY_DONE; fi; "'
assert s.count(old2) == 1, f"old2 count {s.count(old2)}"
s = s.replace(old2, new2, 1)

# 3. opd_gui_launcher_prep_now: mount union bindfs /private/opd_sys_inst -> /System
old3 = (
    '\tprintf("OPD_GUI_PREP plist_rc=%d sh_rc=%d lib_bind_rc=%d ukr=%x scratch=%llx dummy=%u\\n",\n'
    '\t    e1, e2, me, (unsigned int)ukr, (unsigned long long)scratch, (unsigned int)libbind_dummy);'
)
new3 = (
    '\tint sys_me = -1;\n'
    '\tif (ukr == KERN_SUCCESS && scratch != 0) {\n'
    '\t\tsys_me = opd_desktop_bindfs_mount(p, scratch, "/private/opd_sys_inst", "/System", MNT_UNION);\n'
    '\t}\n'
    '\tprintf("OPD_GUI_PREP plist_rc=%d sh_rc=%d lib_bind_rc=%d ukr=%x scratch=%llx dummy=%u sys_bind_rc=%d\\n",\n'
    '\t    e1, e2, me, (unsigned int)ukr, (unsigned long long)scratch, (unsigned int)libbind_dummy, sys_me);'
)
assert s.count(old3) == 1, f"old3 count {s.count(old3)}"
s = s.replace(old3, new3, 1)

out = s.encode("utf-8")
open(P, "wb").write(out)
print("after sha256:", hashlib.sha256(out).hexdigest(), "len:", len(out))

# Reconstruct the bridge script exactly as opd_desktop_bridge_exec_ram does
def extract_c_concat(varname, src):
    m = re.search(r'const char \*' + varname + r'\s*=\s*\n((?:\s*"(?:[^"\\]|\\.)*"\s*)+);', src)
    if not m:
        raise RuntimeError("cannot parse " + varname)
    lits = re.findall(r'"(?:[^"\\]|\\.)*"', m.group(1))
    return "".join(ast.literal_eval(x) for x in lits)

p1 = extract_c_concat("p1", s)
p2_disk = extract_c_concat("p2_disk", s)
guiPrep = extract_c_concat("guiPrep", s)
gopKick = extract_c_concat("gopKick", s)
snapLoop = extract_c_concat("snapLoop", s)
ifOpen = extract_c_concat("ifOpen", s)
tailClose = extract_c_concat("tailClose", s)

# tail is extracted from opd_dp_bridge_sh between tailStart and "; while true"
m_tail = re.search(r'static const char opd_dp_bridge_sh\[\]\s*=\s*((?:\s*"(?:[^"\\]|\\.)*"\s*)+);', s)
assert m_tail, "opd_dp_bridge_sh not found"
opd_dp_bridge_sh = "".join(ast.literal_eval(x) for x in re.findall(r'"(?:[^"\\]|\\.)*"', m_tail.group(1)))
tailStart = "/bin/mkdir -p /private/var/db/com.apple.xpc.launchd"
ti = opd_dp_bridge_sh.index(tailStart)
te = opd_dp_bridge_sh.find("; while true", ti)
tail = opd_dp_bridge_sh[ti:te]

bridge = p1 + "disk6" + p2_disk + gopKick + guiPrep + snapLoop + ifOpen + tail + tailClose
print("simulated bridge len:", len(bridge))
assert len(bridge) < 12000
open("/work/tools/_g1_fix2_bridge.sh", "w").write(bridge)
print("FIX2_PATCH_OK")
