#!/usr/bin/env python3
import os  # added for portable OPD_WORKSPACE/OPD_SERIAL env configuration
"""Offline isolated builder + ABI verifier for the prototype IOAccelSwiftShader archive.

Strictly isolated:
  - Compiles ONLY src/IOAccelSwiftShader.cpp and generated binding assembly with the
    kernel's own clang flags from IOPlatformExpert.cpo.json (read-only).
  - Never links a kernel, never runs prelink/run_wpfix, never touches xnu-work or board.toml.
  - Redirects TMPDIR into drivers/SwiftShaderPrep/build/tmp. Writes ONLY into drivers/SwiftShaderPrep/.

Usage inside container opd2405-build (or from host, auto docker exec):
  python3 build_ioaccel_swiftshader.py [--in-container]
"""
import argparse
import collections
import hashlib
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys

HERE = Path(__file__).resolve().parent
DEFAULT_TREE = Path('/work/repos/UniXNU-main/out/opd2405/macos-27.3-26C5035r/opd2405/tree')
DEFAULT_CONTAINER = 'opd2405-build'

EXTRA_FLAGS = [
    '-Wall', '-Wextra', '-Werror',
    '-Wno-unused-parameter', '-Wno-c99-designator', '-Wno-reorder-init-list',
    '-Wno-deprecated-enum-enum-conversion', '-Wno-unnecessary-virtual-specifier',
    '-Wno-missing-include-dirs', '-Wno-deprecated-declarations',
    '-Wno-missing-field-initializers', '-Wno-padded', '-Wno-shorten-64-to-32',
]

REQUIRED_TIER3_SYMS = (
    '__ZTV18IOAccelSwiftShader',
    '__ZTV28IOAccelSwiftShaderUserClient',
    '_native_swiftshader_accelerator_probe',
    '__GLOBAL__sub_I_IOAccelSwiftShader.cpp',
)


def sha256_file(p: Path) -> str:
    h = hashlib.sha256()
    with open(p, 'rb') as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b''):
            h.update(chunk)
    return h.hexdigest()


def load_json_loose(text: str) -> dict:
    return json.JSONDecoder().raw_decode(text.strip())[0]


def macho_parse(data: bytes) -> dict:
    magic, cpu = struct.unpack_from('<2I', data, 0)
    assert magic == 0xfeedfacf, f'Not Mach-O64: {magic:#x}'
    ncmds = struct.unpack_from('<I', data, 16)[0]
    off = 32
    segments, symoff, nsyms, stroff = [], 0, 0, 0
    for _ in range(ncmds):
        cmd, cmdsize = struct.unpack_from('<2I', data, off)
        if cmd == 0x19:
            nsects = struct.unpack_from('<I', data, off + 64)[0]
            for j in range(nsects):
                s = off + 72 + 80 * j
                segname = data[s - 16:s].rstrip(b'\0').decode(errors='replace')
                sectname = data[s:s + 16].rstrip(b'\0').decode(errors='replace')
                addr, size, fileoff = struct.unpack_from('<QQI', data, s + 32)
                rel_off, rel_count = struct.unpack_from('<2I', data, s + 56)
                segments.append({'seg': segname, 'sect': sectname, 'addr': addr, 'size': size,
                                 'offset': fileoff, 'rel_off': rel_off, 'rel_count': rel_count})
        elif cmd == 2:
            symoff, nsyms, stroff, _ = struct.unpack_from('<4I', data, off + 8)
        off += cmdsize
    symbols = []
    for i in range(nsyms):
        strx, n_type, n_sect, n_desc, n_value = struct.unpack_from('<IBBHQ', data, symoff + i * 16)
        end = data.index(b'\0', stroff + strx)
        name = data[stroff + strx:end].decode(errors='replace')
        symbols.append({'name': name, 'type': n_type, 'sect': n_sect, 'desc': n_desc, 'value': n_value})
    return {'segments': segments, 'symbols': symbols}


def rewrite_macho_object(src: Path, dst: Path, globalize_sym: str = None) -> dict:
    raw = bytearray(src.read_bytes())
    assert struct.unpack_from('<I', raw, 0)[0] == 0xfeedfacf
    ncmds = struct.unpack_from('<I', raw, 16)[0]
    cur = 32
    removed = 0
    symoff = nsyms = stroff = 0
    for _ in range(ncmds):
        cmd, cmdsize = struct.unpack_from('<2I', raw, cur)
        if cmd == 0x19:
            for s_off in range(cur + 72, cur + cmdsize, 80):
                sname = bytes(raw[s_off:s_off + 16]).rstrip(b'\0').decode()
                if sname == '__mod_init_func':
                    struct.pack_into('<Q', raw, s_off + 40, 0)
                    struct.pack_into('<II', raw, s_off + 56, 0, 0)
                    removed += 1
        elif cmd == 2:
            symoff, nsyms, stroff, _ = struct.unpack_from('<4I', raw, cur + 8)
        cur += cmdsize
    found = False
    if globalize_sym:
        for i in range(nsyms):
            pos = symoff + i * 16
            strx = struct.unpack_from('<I', raw, pos)[0]
            end = raw.index(0, stroff + strx)
            if bytes(raw[stroff + strx:end]).decode() == globalize_sym:
                raw[pos + 4] |= 0x01
                found = True
        if not found:
            raise SystemExit(f'Globalize symbol not found: {globalize_sym}')
    dst.write_bytes(bytes(raw))
    return {'mod_init_sections_zeroed': removed, 'static_init_globalized': bool(globalize_sym)}


def make_compile_command(record: dict, src: Path, dst: Path, out_dir: Path, extra=()) -> list:
    raw = record['arguments']
    cmd = []
    i = 0
    while i < len(raw):
        v = raw[i]
        if v == record['file']:
            cmd.append(str(src)); i += 1
        elif v == '-o':
            i += 2
        elif record.get('output') and v == record['output']:
            i += 1
        elif v in ('-MF', '-MT', '-MQ', '-MJ'):
            i += 2
        elif v in ('-MD', '-MMD', '-MP', '-c') or v.startswith('-W'):
            i += 1
        elif v == '-Xclang' and i + 1 < len(raw) and raw[i + 1].startswith('-W'):
            i += 2
        else:
            cmd.append(v); i += 1
    osfmk = Path(record['directory']).parents[4] / '.cache/xnu-work/osfmk'
    cmd += ['-c', '-o', str(dst), '-I', str(HERE / 'include'), '-I', str(out_dir), '-I', str(osfmk)]
    cmd += EXTRA_FLAGS + list(extra)
    return cmd


def load_kernel_macho_symbols(km_path: Path, nm_tool: str, out_dir: Path) -> tuple:
    """Return (defined_map {name: (va, type_char, owner)}); owner is kext bundle id or '<native>' for main kernel text."""
    txt_path = out_dir / 'kernel-macho-llvm-nm.txt'
    if txt_path.is_file():
        lines = txt_path.read_text(errors='replace').splitlines()
    else:
        proc = subprocess.run([nm_tool, str(km_path)], capture_output=True, text=True, check=True)
        lines = proc.stdout.splitlines()
        txt_path.write_text(proc.stdout)
    dmap = {}
    owner = '<native>'
    for l in lines:
        s = l.strip()
        if s.startswith('Symbols for ') and s.endswith(':'):
            owner = s[len('Symbols for '):-1]
            continue
        parts = s.split()
        if len(parts) >= 3 and parts[-2] in ('T', 't', 'D', 'd', 'S', 's', 'B', 'b', 'C', 'R', 'r'):
            try:
                va = int(parts[-3], 16)
            except ValueError:
                continue
            if va:
                # First seen owner wins for concrete symbol address (unique per definition).
                if parts[-1] not in dmap or dmap[parts[-1]][1] == owner:
                    dmap[parts[-1]] = (va, parts[-2], owner)
    return dmap, txt_path


def read_vtable_divs(km_data: bytes, segments: list, vtable_va: int, count: int = 272) -> tuple:
    off = None
    for vmaddr, vmsize, fileoff, filesize in segments:
        if vmaddr <= vtable_va + 16 and vtable_va + 16 + count * 8 <= vmaddr + filesize:
            off = fileoff + (vtable_va - vmaddr)
            break
    if off is None:
        raise SystemExit(f'Vtable VA {vtable_va:#x} not mapped in kernel.macho segments')
    words = struct.unpack_from(f'<{count}Q', km_data, off + 16)
    divs = [(w >> 32) & 0xffff if (w >> 63) else None for w in words]
    return divs, words


def compiled_vtable_entries(obj_data: bytes, m: dict, vt_sym: str, count: int = 272) -> tuple:
    vt_val = next(s['value'] for s in m['symbols'] if s['name'] == vt_sym)
    entries = {}
    for seg in m['segments']:
        if seg['addr'] <= vt_val < seg['addr'] + seg['size']:
            for i in range(seg['rel_count']):
                offset, bits = struct.unpack_from('<2I', obj_data, seg['rel_off'] + i * 8)
                if (bits >> 27) & 1 and (bits >> 25) & 3 == 3 and (bits >> 28) == 11:
                    sym_idx = bits & 0xffffff
                    target = m['symbols'][sym_idx]['name']
                    word = struct.unpack_from('<Q', obj_data, seg['offset'] + offset)[0]
                    entries[seg['addr'] + offset] = (target, word)
    out = [entries.get(vt_val + 16 + i * 8) for i in range(count)]
    extra_tail = entries.get(vt_val + 16 + count * 8)
    missing = [i for i, e in enumerate(out) if e is None]
    return out, missing, extra_tail


def run_container(args) -> int:
    cont_root = args.container_root.rstrip('/')
    cmd = ['docker', 'exec', '-w', f'{cont_root}/drivers/SwiftShaderPrep', args.container,
           'python3', f'{cont_root}/drivers/SwiftShaderPrep/build_ioaccel_swiftshader.py', '--in-container']
    return subprocess.run(cmd).returncode


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--in-container', action='store_true')
    ap.add_argument('--container', default=DEFAULT_CONTAINER)
    ap.add_argument('--container-root', default='/work')
    ap.add_argument('--tree', type=Path, default=DEFAULT_TREE)
    args = ap.parse_args()

    tree = args.tree.resolve()
    record_path = tree / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json'
    if not args.in_container and not record_path.is_file():
        return run_container(args)

    out = HERE / 'build'
    out.mkdir(parents=True, exist_ok=True)
    for sub in ('tmp', 'module_cache'):
        (out / sub).mkdir(exist_ok=True)
    if not record_path.is_file():
        raise SystemExit(f'Missing compile record: {record_path}')

    record = load_json_loose(record_path.read_text())
    km_path = tree.parent / 'kernel/kernel.macho'
    kj = json.loads((km_path.parent / 'kernel.json').read_text())
    collection_slide = int(str(kj['collection_slide']), 0)
    km_sha = sha256_file(km_path)
    native_macho = tree / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/mach.development.bcm2837.unstripped.noctf'

    nm_tool = shutil.which('llvm-nm') or '/usr/bin/llvm-nm'
    ar_tool = shutil.which('llvm-ar') or '/usr/bin/llvm-ar'
    clang = record['arguments'][0]

    km_defined, _ = load_kernel_macho_symbols(km_path, nm_tool, out)
    if '__ZTV18IOAccelSwiftShader' in km_defined:
        raise SystemExit('Unexpected: kernel.macho already defines __ZTV18IOAccelSwiftShader')

    def km_owner(name):
        v = km_defined.get(name)
        return v[2] if v and len(v) >= 3 else '<native>'

    def is_native_owner(owner):
        return owner in ('<native>', 'com.apple.kernel', 'kernel')

    km_data = km_path.read_bytes()
    top_segs = []
    ncmds = struct.unpack_from('<I', km_data, 16)[0]
    off = 32
    for _ in range(ncmds):
        cmd, cs = struct.unpack_from('<2I', km_data, off)
        if cmd == 0x19:
            vmaddr, vmsize, fileoff, filesize = struct.unpack_from('<4Q', km_data, off + 24)
            top_segs.append((vmaddr, vmsize, fileoff, filesize))
        off += cs

    # Native XNU defined symbols: native portion of prelinked kernel.macho + unstripped noctf if present.
    # Native symbols MUST be left undefined for native `ld` so they relocate with native kernel text;
    # only closed prelinked kext collection symbols are bound to fixed VAs.
    native_defined = {n for n, v in km_defined.items() if len(v) >= 3 and is_native_owner(v[2])}
    noctf_present = native_macho.is_file()
    if noctf_present:
        nproc = subprocess.run([nm_tool, '--defined-only', str(native_macho)], capture_output=True, text=True)
        if nproc.returncode == 0:
            for l in nproc.stdout.splitlines():
                p = l.strip().split()
                if p:
                    native_defined.add(p[-1])

    # Fixture cross-check (read-only).
    fixture = json.loads((HERE / 'abi/ioaccelerator-base-abi-26C5035r.json').read_text()) \
        if (HERE / 'abi/ioaccelerator-base-abi-26C5035r.json').is_file() else None

    # Compile main source. Try base macro variant IOACCEL_BASE_DISPATCH=0 first; verify exact 272 vtable slots
    # and all 272 PAC discriminators vs original __ZTV13IOAccelerator.
    orig_accel_divs, _ = read_vtable_divs(km_data, top_segs, km_defined['__ZTV13IOAccelerator'][0], 272)
    orig_uc_divs = None
    orig_uc_count = 306
    if '__ZTV12IOUserClient' in km_defined:
        orig_uc_divs, _ = read_vtable_divs(km_data, top_segs, km_defined['__ZTV12IOUserClient'][0], orig_uc_count)

    src = HERE / 'src/IOAccelSwiftShader.cpp'
    raw_obj = out / 'IOAccelSwiftShader.o'
    chosen_variant = None
    env = dict(os.environ, TMPDIR=str(out / 'tmp'), MODULE_CACHE_DIR=str(out / 'module_cache'))
    compile_logs = []
    for variant in (0, 1):
        cmd = make_compile_command(record, src, raw_obj, out, [f'-DIOACCEL_BASE_DISPATCH={variant}'])
        proc = subprocess.run(cmd, cwd=record['directory'], env=env, capture_output=True, text=True)
        compile_logs.append(f'=== variant {variant} rc={proc.returncode}\n{proc.stdout}{proc.stderr}\n')
        if proc.returncode != 0:
            continue
        m_tmp = macho_parse(raw_obj.read_bytes())
        vt_val = next((s['value'] for s in m_tmp['symbols'] if s['name'] == '__ZTV18IOAccelSwiftShader'), None)
        if vt_val is None:
            continue
        entries, missing, extra_tail = compiled_vtable_entries(raw_obj.read_bytes(), m_tmp, '__ZTV18IOAccelSwiftShader')
        if missing or extra_tail is not None:
            continue
        divs = [((w >> 32) & 0xffff) if (w >> 63) else None for (_, w) in entries]
        mismatch = [i for i in range(272) if divs[i] != orig_accel_divs[i]]
        if not mismatch:
            chosen_variant = variant
            break
        compile_logs.append(f'variant {variant} vtable div mismatches: {mismatch}\n')

    (out / 'compile.log').write_text('\n'.join(compile_logs))
    if chosen_variant is None:
        raise SystemExit(f'No IOAccelerator vtable variant matched all 272 original diversities; see {out / "compile.log"}')
    print(f'compile OK (IOACCEL_BASE_DISPATCH={chosen_variant}), 272/272 IOAccelSwiftShader vtable PAC diversities match original IOAccelerator', flush=True)

    late_obj = out / 'IOAccelSwiftShader.late.o'
    post_info = rewrite_macho_object(raw_obj, late_obj, '__GLOBAL__sub_I_IOAccelSwiftShader.cpp')

    # Verify UserClient vtable too.
    m = macho_parse(late_obj.read_bytes())
    uc_entries, uc_missing, uc_extra = compiled_vtable_entries(late_obj.read_bytes(), m, '__ZTV28IOAccelSwiftShaderUserClient', orig_uc_count)
    uc_mismatch = []
    if uc_missing or uc_extra is not None:
        uc_mismatch = [f'layout_mismatch missing={uc_missing[:5]} extra_tail={uc_extra is not None}']
    elif orig_uc_divs is not None:
        uc_mismatch = [i for i in range(orig_uc_count) if (uc_entries[i][1] >> 32) & 0xffff != orig_uc_divs[i]]

    # Aggregate undefined symbols across archive objects.
    all_objs = [late_obj]
    defined_all, undef_all, weak_undef_all = set(), set(), set()
    for o in all_objs:
        mo = macho_parse(o.read_bytes())
        for s in mo['symbols']:
            ntype = s['type']
            if (ntype & 0x0e) in (0x0e, 0x02):
                defined_all.add(s['name'])
            elif (ntype & 0x0e) == 0:
                undef_all.add(s['name'])
                if ntype & 0x40:
                    weak_undef_all.add(s['name'])
    remaining_undef = sorted(undef_all - defined_all)

    # Bind non-native imports to prelinked kernel.macho collection addresses (functions via bti c; b trampolines,
    # data via .set absolute address). Symbols already defined in native XNU are left to the native linker.
    bindings = {}
    native_satisfied = []
    unresolved = []
    for u in remaining_undef:
        if u in native_defined:
            native_satisfied.append(u)
        elif u in km_defined and km_defined[u][0] >= 0xfffffff000000000:
            bindings[u] = (km_defined[u][0], km_defined[u][1])
        else:
            unresolved.append(u)

    # Only archive-local undefined symbols (after bindings) remain for native ld; check they are native-defined.
    bindings_defined_names = set(bindings.keys()) | {f'{k}.original' for k, v in bindings.items() if not (v[1].upper() in ('D', 'S', 'B', 'R') or k.endswith('gMetaClassE') or k.endswith('metaClassE') or k.endswith('superClassE') or k.startswith('__ZTV') or k.startswith('__ZTI'))}

    text_asm, addr_asm = '.text\n.p2align 2\n', ''
    for name, (va, tchar) in sorted(bindings.items()):
        is_data = tchar.upper() in ('D', 'S', 'B', 'R') or name.endswith('gMetaClassE') or name.endswith('metaClassE') or name.endswith('superClassE') or name.startswith('__ZTV') or name.startswith('__ZTI')
        if is_data:
            addr_asm += f'.globl {name}\n.set {name}, {va:#x}\n'
        else:
            addr_asm += f'.globl {name}.original\n.set {name}.original, {va:#x}\n'
            text_asm += f'.globl {name}\n{name}:\n bti c\n b {name}.original\n'

    b_s = out / 'accel-bindings.S'
    a_s = out / 'accel-addresses.S'
    b_s.write_text(text_asm)
    a_s.write_text(addr_asm)
    asm_objs = []
    for apath in (b_s, a_s):
        o = apath.with_suffix('.o')
        subprocess.run([clang, '-target', 'arm64e-apple-ios27.0.0', '-c', str(apath), '-o', str(o)],
                       check=True, env=env)
        asm_objs.append(o)
    all_objs.extend(asm_objs)

    archive = out / 'libIOAccelSwiftShader.a'
    archive.unlink(missing_ok=True)
    subprocess.run([ar_tool, 'rcs', str(archive), *[str(o) for o in all_objs]], check=True)

    # Final archive-level symbol audit via llvm-nm + Mach-O parse across all objects.
    nm_all = subprocess.run([nm_tool, '-m', str(archive)], capture_output=True, text=True).stdout
    (out / 'llvm-nm-all.txt').write_text(nm_all)
    (out / 'undefined_symbols.txt').write_text('\n'.join(remaining_undef) + '\n')

    final_undef, final_def, final_weak = set(), set(), set()
    for o in all_objs:
        mo = macho_parse(o.read_bytes())
        for s in mo['symbols']:
            ntype = s['type']
            if (ntype & 0x0e) in (0x0e, 0x02):
                final_def.add(s['name'])
            elif (ntype & 0x0e) == 0:
                final_undef.add(s['name'])
                if ntype & 0x40:
                    final_weak.add(s['name'])
    still_undef = sorted(final_undef - final_def)
    still_weak = sorted(final_weak - final_def)
    still_missing = [n for n in still_undef if n not in native_defined]

    # Check global symbol collisions with native noctf.
    global_counts = collections.Counter()
    for o in all_objs:
        for s in macho_parse(o.read_bytes())['symbols']:
            if (s['type'] & 0x0e) in (0x0e, 0x02) and (s['type'] & 1):
                global_counts[s['name']] += 1
    dup_internal = sorted(n for n, c in global_counts.items() if c > 1)
    collisions_native = sorted(n for n in global_counts if n in native_defined)

    # Cross-check fixture addresses vs kernel.macho symbols.
    fixture_check = {}
    if fixture:
        slide = int(fixture['collection_slide'], 16)
        for label, key in (('metaclass', 'metaclass'), ('ctor', 'protected_compatible_constructor_aliases'),
                           ('dtor', 'nondeleting_destructor')):
            fva = int(fixture[key][0] if isinstance(fixture[key], list) else fixture[key], 16) + slide
            name = {'metaclass': '__ZN13IOAccelerator10gMetaClassE', 'ctor': '__ZN13IOAcceleratorC2EPK11OSMetaClass',
                    'dtor': '__ZN13IOAcceleratorD2Ev'}[label]
            kmva = km_defined.get(name, (None,))[0]
            fixture_check[label] = {'fixture_va_plus_slide': hex(fva), 'kernel_macho_sym_va': hex(kmva) if kmva else None,
                                    'match': fva == kmva}

    tier3_presence = {s: (s in final_def) for s in REQUIRED_TIER3_SYMS}
    report = {
        'archive': str(archive),
        'archive_bytes': archive.stat().st_size,
        'archive_sha256': sha256_file(archive),
        'objects': [o.name for o in all_objs],
        'source_sha256': {str(src.relative_to(HERE)): sha256_file(src),
                          str((HERE / 'include/OriginalIOAccelerator.h').relative_to(HERE)): sha256_file(HERE / 'include/OriginalIOAccelerator.h')},
        'kernel_macho': str(km_path),
        'kernel_macho_sha256': km_sha,
        'collection_slide': hex(collection_slide),
        'native_noctf': str(native_macho),
        'native_noctf_present_at_build': noctf_present,
        'native_defined_symbols_count': len(native_defined),
        'native_kernel_section_symbol_count': sum(1 for n, v in km_defined.items() if len(v) >= 3 and is_native_owner(v[2])),
        'IOACCEL_BASE_DISPATCH_variant': chosen_variant,
        'instance_size_static_assert': 136,
        'accel_vtable_entries': 272,
        'accel_vtable_pac_diversities_matched': 272,
        'userclient_vtable_entries': orig_uc_count,
        'userclient_vtable_pac_diversities_matched': (0 if uc_mismatch else orig_uc_count),
        'userclient_vtable_pac_mismatches': uc_mismatch,
        'postprocess': post_info,
        'tier3_required_symbols_present': tier3_presence,
        'undefined_after_library_internal': len(still_undef),
        'remaining_undefined_symbols_after_native': [n for n in still_undef if n not in native_defined and n not in [f'{k}.original' for k in bindings]],
        'unresolved_after_native_and_bindings': still_missing,
        'weak_undefined_remaining': still_weak,
        'native_satisfied_undefined_count': len(native_satisfied),
        'kext_collection_bound_symbols_count': len(bindings),
        'kext_collection_bound_symbols': {k: hex(v[0]) for k, v in sorted(bindings.items())},
        'left_undefined_for_native_ld': sorted(n for n in still_undef),
        'duplicate_definitions_internal': dup_internal,
        'collisions_with_native_kernel': collisions_native,
        'fixture_cross_check': fixture_check,
    }
    (out / 'build-report.json').write_text(json.dumps(report, indent=2) + '\n')
    (out / 'undefined_imports.json').write_text(json.dumps({
        'archive': str(archive),
        'undefined_before_binding': remaining_undef,
        'native_satisfied': native_satisfied,
        'bound_to_kernel_macho_collection': sorted(bindings),
        'unresolved_after_native_and_bindings': still_missing,
    }, indent=2) + '\n')

    print(json.dumps({k: report[k] for k in ('archive', 'archive_bytes', 'userclient_vtable_pac_mismatches',
          'tier3_required_symbols_present', 'unresolved_after_native_and_bindings',
          'weak_undefined_remaining', 'native_satisfied_undefined_count',
          'kext_collection_bound_symbols_count', 'duplicate_definitions_internal',
          'collisions_with_native_kernel', 'fixture_cross_check')}, indent=2), flush=True)
    if still_missing or still_weak or dup_internal or collisions_native or uc_mismatch or any(not v for v in tier3_presence.values()):
        return 2
    return 0


if __name__ == '__main__':
    sys.exit(main())
