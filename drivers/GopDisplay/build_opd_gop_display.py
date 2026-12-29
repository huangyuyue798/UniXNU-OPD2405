#!/usr/bin/env python3
import os  # added for portable OPD_WORKSPACE/OPD_SERIAL env configuration
"""Offline single-driver compiler + archiver for OPD2405 GopDisplay (libOpdGopDisplay.a).

Strictly isolated:
  - Only compiles OpdGopDisplay.cpp, OpdGopDisplaySupport.cpp and two generated binding
    assembly files with the kernel's own clang command from IOPlatformExpert.cpo.json.
  - Writes ONLY into drivers/GopDisplay/build/ (objects, static archive, generated ABI
    header, symbol reports). Never links a kernel, never runs prelink, never touches
    xnu-work or shared build directories (TMPDIR is redirected into our build/tmp).

Can be run on Windows host (re-executes itself inside Docker container opd2405-build via
`docker exec`, using container path /work/drivers/GopDisplay/build_opd_gop_display.py) or
directly inside Linux container:
  python3 /work/drivers/GopDisplay/build_opd_gop_display.py
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys

HERE = Path(__file__).resolve().parent
DEFAULT_TREE = Path("/work/repos/UniXNU-main/out/opd2405/macos-27.3-26C5035r/opd2405/tree")
DEFAULT_CONTAINER = "opd2405-build"
CLASS_NAME = "OpdGopDisplay"
VT_SYM = "__ZTV13OpdGopDisplay"
OWN_PREFIXES = ("__ZN13OpdGopDisplay", "__ZNK13OpdGopDisplay", "__ZThn13OpdGopDisplay",
                "__ZTv0_n24_N13OpdGopDisplay")
FAMILY_CLASS_MANGLED = "25IOMobileFramebufferLegacy"
STATIC_INIT_SYM = "__GLOBAL__sub_I_OpdGopDisplay.cpp"

EXTRA_FLAGS = [
    "-DNATIVE_LEGACY_MACOS=1",
    "-DNATIVE_LEGACY_CANCEL_SWAPS=1",
    "-DNATIVE_LEGACY_DEFAULT_SURFACE=1",
    "-Wall", "-Wextra", "-Werror",
    "-Wno-unused-parameter", "-Wno-c99-designator", "-Wno-reorder-init-list",
    "-Wno-deprecated-enum-enum-conversion", "-Wno-unnecessary-virtual-specifier",
    "-Wno-missing-include-dirs", "-Wno-deprecated-declarations",
    "-Wno-missing-field-initializers", "-Wno-padded", "-Wno-shorten-64-to-32",
]


def sha256_file(p: Path) -> str:
    h = hashlib.sha256()
    with open(p, "rb") as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()


def load_json_loose(text: str) -> dict:
    return json.JSONDecoder().raw_decode(text.strip())[0]


def discriminator(name: str) -> int:
    """clang ptrauth_string_discriminator: SipHash-2-4 with fixed key, mod 0xffff, plus 1."""
    mask = (1 << 64) - 1
    rotl = lambda x, b: ((x << b) | (x >> (64 - b))) & mask
    key = bytes([0xb5, 0xd4, 0xc9, 0xeb, 0x79, 0x10, 0x4a, 0x79, 0x6f, 0xec, 0x8b, 0x1b, 0x42, 0x87, 0x81, 0xd4])
    k0, k1 = struct.unpack('<2Q', key)
    v = [0x736f6d6570736575 ^ k0, 0x646f72616e646f6d ^ k1, 0x6c7967656e657261 ^ k0, 0x7465646279746573 ^ k1]

    def rounds(n):
        for _ in range(n):
            v[0] = (v[0] + v[1]) & mask; v[1] = rotl(v[1], 13) ^ v[0]; v[0] = rotl(v[0], 32)
            v[2] = (v[2] + v[3]) & mask; v[3] = rotl(v[3], 16) ^ v[2]
            v[0] = (v[0] + v[3]) & mask; v[3] = rotl(v[3], 21) ^ v[0]
            v[2] = (v[2] + v[1]) & mask; v[1] = rotl(v[1], 17) ^ v[2]; v[2] = rotl(v[2], 32)
    data = name.encode()
    full = len(data) & ~7
    for i in range(0, full, 8):
        m = struct.unpack_from('<Q', data, i)[0]
        v[3] ^= m; rounds(2); v[0] ^= m
    b = len(data) << 56 & mask
    for i, c in enumerate(data[full:]):
        b |= c << (8 * i)
    v[3] ^= b; rounds(2); v[0] ^= b; v[2] ^= 0xff; rounds(4)
    return (v[0] ^ v[1] ^ v[2] ^ v[3]) % 0xffff + 1


def generate_abi_header(abi_path: Path, build_dir: Path, slide: int) -> tuple:
    abi = json.loads(abi_path.read_text())
    BASE = abi.get('base_slots', 168)
    D, R, N = abi['display'], abi['request'], abi.get('notify', {})
    slots = [(int(t, 16), int(d, 16)) for t, d in abi['slots']]
    prototypes = abi.get('prototypes', {})
    by_slot = {slot: name for name, slot in abi['methods'].items()}
    pure_target = int(abi['pure_target'], 16)
    pure = {i for i, (t, _) in enumerate(slots) if t == pure_target}
    renames = []
    for base, (name, suffix) in abi['names'].items():
        mangled = f'_ZN25IOMobileFramebufferLegacy{len(name)}{name}{suffix}'
        slot = abi['methods'].get(base) or int(base[len('opaque'):])
        if discriminator(mangled) != slots[slot][1]:
            raise SystemExit(f'PAC diversity mismatch for reviewed name {name} at slot {slot}')
        renames.append(f'#define {base} {name}\n')
    leaves = ' '.join(f'LEAF({i})' for i in abi['leaves'])
    macos = 'current' in D
    macos_constants = (
        '#ifndef NATIVE_LEGACY_MACOS\n#define NATIVE_LEGACY_MACOS 1\n#endif\n'
        f"static constexpr unsigned kLegacyCurrentSwap={D['current']};\n"
        f"static constexpr unsigned kRequestDropReasons={R.get('drop_reasons', 0)},kRequestSwapInfoA={R.get('swap_info_a', 0)},kRequestSwapInfoB={R.get('swap_info_b', 0)};\n"
        f"static constexpr unsigned kLegacySwapInfoTime={D.get('swap_info_time', 0)},kLegacySwapInfoHeld={D.get('swap_info_held', 0)};\n"
        f"static constexpr unsigned kNotifyAsyncReference={N.get('async_reference', 0)},kNotifyMask={N.get('mask', 0)},kNotifyLastTime={N.get('last_time', 0)};\n"
    ) if macos else ''
    protection_define = '#define NATIVE_LEGACY_PROTECTION_BITS 1\n' if 'protectionBits' in abi['methods'] else ''

    header = f'''// SPDX-License-Identifier: BSD-2-Clause-Patent
// Generated by build_opd_gop_display.py from {abi_path.name} (macOS 27.3 26C5035r).
// Each original slot is declared under a name whose pointer-authentication string
// discriminator equals the slot's PAC diversity; only qualified prototypes are called.
#pragma once
#include <IOKit/IOService.h>
#include <libkern/libkern.h>
extern "C" OSObject *native_legacy_default_surface_create(OSObject *,uint32_t,uint32_t);
struct OriginalLegacySwapRequest;
struct OriginalLegacyStateRequest {{uint32_t skipRequested,requested,skipPowered,powered;uint8_t changed;uint8_t pad[11];}};
static constexpr unsigned kLegacyVsyncClients={D['vsync_clients']};
static constexpr unsigned kRequestRect0={R['rect0']},kRequestRect1={R['rect1']},kRequestMasks={R['masks']},kRequestOptions={R['options']},kRequestDims={R['dims']},kRequestSurfaces={R['surfaces']},kRequestNext={R['next']};
#define NATIVE_LEGACY_LEAVES(LEAF) {leaves}
#define NATIVE_LEGACY_DEFAULT_SURFACE 1
#define NATIVE_LEGACY_CANCEL_SWAPS 1
{protection_define}{macos_constants}static constexpr unsigned kLegacyDefaultSurface={D['default_surface']};
{''.join(renames)}class IOMobileFramebufferLegacy : public IOService {{
 OSDeclareAbstractStructors(IOMobileFramebufferLegacy)
 unsigned char originalPrivate[{abi['instance_size']}-sizeof(IOService)];
public:
 bool installDefaultSurface(uint32_t width,uint32_t height) {{
  auto self=reinterpret_cast<unsigned char *>(this);
  OSObject *root=nullptr,*surface=nullptr;
  memcpy(&surface,self+kLegacyDefaultSurface,sizeof(surface));
  if(surface)return true;
  memcpy(&root,self+{D['surface_root']},sizeof(root));
  if(!root)return false;
  surface=native_legacy_default_surface_create(root,width,height);
  if(!surface)return false;
  memcpy(self+kLegacyDefaultSurface,&surface,sizeof(surface));
  return true;
 }}
 void installBootDimensions(uint32_t width,uint32_t height) {{
  memcpy(reinterpret_cast<unsigned char *>(this)+{D['width']},&width,4);memcpy(reinterpret_cast<unsigned char *>(this)+{D['height']},&height,4);
 }}
 const OriginalLegacySwapRequest *pendingSwapRequest() const {{
  const OriginalLegacySwapRequest *request=nullptr;
  memcpy(&request,reinterpret_cast<const unsigned char *>(this)+{D['head']},sizeof(request));return request;
 }}
 const OriginalLegacySwapRequest *queuedAfter(const OriginalLegacySwapRequest *request) const {{
  if(!request)return nullptr;
  const OriginalLegacySwapRequest *next=nullptr;
  memcpy(&next,reinterpret_cast<const unsigned char *>(request)+kRequestNext,sizeof(next));return next;
 }}
 bool activateOnlyPendingSwap(const OriginalLegacySwapRequest *request) {{
  auto self=reinterpret_cast<unsigned char *>(this);
  auto bytes=reinterpret_cast<const unsigned char *>(request);
  const void *current=nullptr,*head=nullptr,*tail=nullptr,*next=nullptr,*previous=nullptr;
  memcpy(&current,self+{D['current']},8);memcpy(&head,self+{D['head']},8);memcpy(&tail,self+{D['tail']},8);
  if(!request || current || head!=request)return false;
  memcpy(&next,bytes+{R['next']},8);memcpy(&previous,bytes+{R['prev']},8);
  if(previous!=self+{D['head']})return false;
  if(next) {{
   const void *link=self+{D['head']};
   memcpy(const_cast<unsigned char *>(reinterpret_cast<const unsigned char *>(next))+{R['prev']},&link,8);
  }} else if(tail!=bytes+{R['next']})return false;
  memcpy(self+{D['current']},&request,8);
  if(next) {{memcpy(self+{D['head']},&next,8);}}
  else {{const void *empty=nullptr,*emptyTail=self+{D['head']};memcpy(self+{D['head']},&empty,8);memcpy(self+{D['tail']},&emptyTail,8);}}
  return true;
 }}
 void free() override;
 bool init(OSDictionary *properties=nullptr) override;
 IOReturn setProperties(OSObject *) override;
 void systemWillShutdown(IOOptionBits) override;
 IOService *probe(IOService *,SInt32 *) override;
 bool start(IOService *) override;
 void stop(IOService *) override;
 IOWorkLoop *getWorkLoop() const override;
 IOReturn newUserClient(task_t,void *,UInt32,IOUserClient **) override;
 IOReturn setPowerState(unsigned long,IOService *) override;
'''
    for i in range(BASE, len(slots)):
        if i in by_slot:
            header += f' virtual {prototypes[by_slot[i]]};\n'
        elif i in pure:
            header += f' virtual __attribute__((noreturn)) void opaque{i}()=0;\n'
        else:
            header += f' virtual __attribute__((deprecated("Unclassified ABI: never call from source"))) void opaque{i}();\n'
    header += f'}};\nstatic_assert(sizeof(IOMobileFramebufferLegacy)=={abi["instance_size"]},"Actual original instance extent");\n'
    out_h = build_dir / 'OriginalLegacyFramebufferABI.h'
    out_h.write_text(header)
    return abi, slots, pure, BASE, out_h


def make_compile_command(record: dict, src: Path, dst: Path, out_dir: Path, extra=()) -> list:
    raw = record['arguments']
    cmd = []
    i = 0
    while i < len(raw):
        v = raw[i]
        if v == record['file']:
            cmd.append(str(src)); i += 1
        elif v == '-o':
            i += 2  # skip -o and its value
        elif record.get('output') and v == record['output']:
            i += 1
        elif v in ('-MF', '-MT', '-MQ', '-MJ'):
            i += 2
        elif v in ('-MD', '-MMD', '-MP'):
            i += 1
        elif v == '-Xclang' and i + 1 < len(raw) and raw[i + 1].startswith('-W'):
            i += 2
        elif v.startswith('-W') or v == '-c' or v.startswith('-fmodules'):
            i += 1
        else:
            cmd.append(v); i += 1
    cmd = [a for a in cmd if not (record.get('output') and a == record['output'])]
    cmd += ['-c', '-o', str(dst), '-I', str(src.parent), '-I', str(HERE / 'include'),
            '-I', str(out_dir), '-I', str(Path(record['directory']).parents[4] / '.cache/xnu-work/osfmk')]
    cmd += EXTRA_FLAGS + list(extra)
    return cmd


def macho_parse(data: bytes) -> dict:
    magic, cpu, _, _, ncmds, _, _, _ = struct.unpack_from('<8I', data, 0)
    assert magic == 0xfeedfacf and cpu == 0x100000c, f'Not arm64 Mach-O: {magic:#x} {cpu:#x}'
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
    """In-place zero of __mod_init_func section size/relocs + N_EXT on globalize_sym."""
    raw = bytearray(src.read_bytes())
    magic, cpu = struct.unpack_from('<2I', raw, 0)
    assert magic == 0xfeedfacf and cpu == 0x100000c, 'arm64 Mach-O object expected'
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
                raw[pos + 4] |= 0x01  # N_EXT
                found = True
        if not found:
            raise SystemExit(f'Symbol {globalize_sym} not found to globalize')

    dst.write_bytes(bytes(raw))
    m = macho_parse(dst.read_bytes())
    mod_secs = [s for s in m['segments'] if s['sect'] == '__mod_init_func']
    gs = [s for s in m['symbols'] if globalize_sym and s['name'] == globalize_sym and (s['type'] & 1)]
    if not mod_secs or any(s['size'] != 0 for s in mod_secs) or (globalize_sym and not gs):
        raise SystemExit(f'post-rewrite verification failed: mod_secs={len(mod_secs)} gs={len(gs)}')
    return {'mod_init_sections_zeroed': len(mod_secs), 'static_init_globalized': bool(globalize_sym)}


def remove_mod_init_and_globalize(src: Path, dst: Path) -> dict:
    return rewrite_macho_object(src, dst, STATIC_INIT_SYM)


def generate_bindings_asm(out_dir: Path, bindings: dict) -> tuple:
    data_syms = {'__ZN25IOMobileFramebufferLegacy10gMetaClassE', '__ZTV25IOMobileFramebufferLegacy'}
    text, addresses = '.text\n.p2align 2\n', ''
    for name, va in sorted(bindings.items()):
        target = f'{va:#x}'
        if name in data_syms:
            addresses += f'.globl {name}\n.set {name}, {target}\n'
        else:
            addresses += f'.globl {name}.original\n.set {name}.original, {target}\n'
            text += f'.globl {name}\n{name}:\n bti c\n b {name}.original\n'
    (out_dir / 'opd-bindings.S').write_text(text)
    (out_dir / 'opd-addresses.S').write_text(addresses)
    return out_dir / 'opd-bindings.S', out_dir / 'opd-addresses.S'


def run_container(args) -> int:
    cont_root = args.container_root.rstrip('/')
    script_in_cont = f"{cont_root}/drivers/GopDisplay/build_opd_gop_display.py"
    cmd = ['docker', 'exec', '-w', f'{cont_root}/drivers/GopDisplay', args.container,
           'python3', script_in_cont, '--in-container']
    if args.tree:
        # Translate host tree path under workspace to /work/... if applicable.
        cmd += ['--tree', str(args.tree)]
    return subprocess.run(cmd).returncode


def main() -> int:
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--in-container', action='store_true')
    p.add_argument('--container', default=DEFAULT_CONTAINER)
    p.add_argument('--container-root', default='/work')
    p.add_argument('--tree', type=Path, default=None, help='UniXNU build tree root')
    p.add_argument('--out', type=Path, default=None, help='Output dir (default <script dir>/build)')
    p.add_argument('--skip-kernelcache-check', action='store_true')
    args = p.parse_args()

    tree = (args.tree or DEFAULT_TREE).resolve()
    record_path = tree / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json'
    if not args.in_container and not record_path.is_file():
        return run_container(args)

    out = (args.out or (HERE / 'build')).resolve()
    out.mkdir(parents=True, exist_ok=True)
    for sub in ('tmp', 'module_cache'):
        (out / sub).mkdir(exist_ok=True)
    if not record_path.is_file():
        raise SystemExit(f'Compile record missing: {record_path}')
    record = load_json_loose(record_path.read_text())

    # Verify kernelcache identity & collection_slide from kernel.json (read-only).
    kernel_dir = tree.parent / 'kernel'
    kernel_json = kernel_dir / 'kernel.json'
    collection_slide = None
    kernelcache_path = None
    if kernel_json.is_file():
        kj = json.loads(kernel_json.read_text())
        collection_slide = int(str(kj['collection_slide']), 0) if isinstance(kj['collection_slide'], str) else int(kj['collection_slide'])
        kc = kj.get('kernelcache')
        if kc and Path(kc).is_file():
            kernelcache_path = Path(kc)
    abi_fixture = HERE / 'abi/legacy-display-26C5035r.json'
    abi_probe = json.loads(abi_fixture.read_text())
    if collection_slide is None:
        collection_slide = int(abi_probe['collection_slide'], 16)
    if collection_slide != int(abi_probe['collection_slide'], 16):
        raise SystemExit(f'collection_slide {collection_slide:#x} != fixture {abi_probe["collection_slide"]}')

    kc_sha = None
    kc_match = None
    if kernelcache_path:
        kc_sha = sha256_file(kernelcache_path)
        kc_match = (kc_sha == abi_probe['kernelcache_sha256'])
        if not kc_match and not args.skip_kernelcache_check:
            raise SystemExit(f'kernelcache sha256 mismatch: {kc_sha} != {abi_probe["kernelcache_sha256"]}')

    abi, slots, pure, BASE, header_path = generate_abi_header(abi_fixture, out, collection_slide)

    sources = [HERE / 'OpdGopDisplay.cpp', HERE / 'OpdGopDisplaySupport.cpp']
    objects = []
    for src in sources:
        obj = out / (src.stem + '.o')
        cmd = make_compile_command(record, src, obj, out)
        (out / (src.stem + '.compile-command.json')).write_text(json.dumps({'cwd': record['directory'], 'command': cmd}, indent=2) + '\n')
        env = dict(os.environ, TMPDIR=str(out / 'tmp'))
        proc = subprocess.run(cmd, cwd=record['directory'], env=env, capture_output=True, text=True)
        (out / (src.stem + '.compile.log')).write_text(proc.stdout + proc.stderr)
        if proc.returncode != 0 or not obj.is_file() or obj.stat().st_size == 0:
            raise SystemExit(f'{src.name} compile failed (rc={proc.returncode}):\n{(proc.stdout + proc.stderr)[-6000:]}')
        print(f'compiled {src.name} -> {obj.name} ({obj.stat().st_size} B)', flush=True)
        objects.append(obj)

    # Post-process main display object: drop __DATA,__mod_init_func and globalize static-init.
    late_obj = out / 'OpdGopDisplay.late.o'
    post_info = remove_mod_init_and_globalize(objects[0], late_obj)
    # Also remove mod_init section from support object if it emitted one (should be none).
    sup_m = macho_parse(objects[1].read_bytes())
    sup_late = objects[1]
    if any(s['sect'] == '__mod_init_func' for s in sup_m['segments']):
        sup_late = out / 'OpdGopDisplaySupport.late.o'
        rewrite_macho_object(objects[1], sup_late, None)

    # Parse Mach-O symbol table and vtable relocations of OpdGopDisplay.o.
    m = macho_parse(objects[0].read_bytes())
    sym_by_val = {}
    for s in m['symbols']:
        sym_by_val.setdefault(s['value'], s['name'])
    syms = m['symbols']
    vtable_val = next(s['value'] for s in syms if s['name'] == VT_SYM)
    entries = {}
    for seg in m['segments']:
        if seg['addr'] <= vtable_val < seg['addr'] + seg['size']:
            raw = objects[0].read_bytes()
            for i in range(seg['rel_count']):
                offset, bits = struct.unpack_from('<2I', raw, seg['rel_off'] + i * 8)
                if bits >> 27 & 1 and bits >> 25 & 3 == 3 and bits >> 28 == 11:
                    word = struct.unpack_from('<Q', raw, seg['offset'] + offset)[0]
                    target_sym = syms[bits & 0xffffff]['name']
                    entries[seg['addr'] + offset] = (target_sym, word)
    compiled = [entries.get(vtable_val + 16 + i * 8) for i in range(len(slots))]
    if not all(compiled) or (vtable_val + 16 + len(slots) * 8) in entries:
        raise SystemExit(f'Expected exact {len(slots)}-entry vtable, got {sum(1 for x in compiled if x)}')

    bindings = {name: int(va, 16) + collection_slide for name, va in abi['bindings'].items()}
    owned, native = [], []
    for i, (name, word) in enumerate(compiled):
        if word >> 63 == 0 or (word >> 32) & 0xffff != slots[i][1]:
            raise SystemExit(f'Vtable PAC diversity mismatch at slot {i}: sym={name} word={word:#x} expected div={slots[i][1]:#x}')
        if name.startswith(OWN_PREFIXES):
            owned.append(i)
        elif FAMILY_CLASS_MANGLED in name:
            if i in pure:
                raise SystemExit(f'Unresolved original abstract slot in vtable: {i} {name}')
            if bindings.get(name, slots[i][0] + collection_slide) != slots[i][0] + collection_slide:
                raise SystemExit(f'Conflicting binding address for {name}')
            bindings[name] = slots[i][0] + collection_slide
        else:
            family_lo, family_hi = int(abi['family_text'][0], 16), int(abi['family_text'][1], 16)
            if not (i < BASE and not (family_lo <= slots[i][0] < family_hi)):
                raise SystemExit(f'Slot {i} ({name}) unexpectedly overrides original family method')
            native.append(i)
    if not pure <= set(owned):
        raise SystemExit(f'Pure slots not owned: {sorted(pure - set(owned))}')

    family_undef = [s['name'] for s in syms if (s['type'] & 0x0e) == 0 and FAMILY_CLASS_MANGLED in s['name']]
    missing_family_bindings = [n for n in family_undef if n not in bindings]
    if missing_family_bindings:
        raise SystemExit(f'Family imports missing from bindings: {missing_family_bindings}')

    # Emit and compile binding trampolines & absolute addresses (two separate objects like upstream).
    b_asm, a_asm = generate_bindings_asm(out, bindings)
    target_triple = next((a.split('=', 1)[1] for a in record['arguments'] if a.startswith('--target=')), 'arm64e-apple-ios27.0')
    clang = record['arguments'][0]
    asm_objs = []
    for asm_path in (b_asm, a_asm):
        o = asm_path.with_suffix('.o')
        cmd = [clang, f'--target={target_triple}', '-c', str(asm_path), '-o', str(o)]
        proc = subprocess.run(cmd, capture_output=True, text=True, env=dict(os.environ, TMPDIR=str(out / 'tmp')))
        if proc.returncode != 0:
            raise SystemExit(f'asm compile failed {asm_path}: {proc.stderr}')
        asm_objs.append(o)

    all_objs = [late_obj, sup_late, *asm_objs]
    archive = out / 'libOpdGopDisplay.a'
    archive.unlink(missing_ok=True)
    ar = shutil.which('llvm-ar') or '/usr/bin/llvm-ar'
    subprocess.run([ar, 'rcs', str(archive), *[str(x) for x in all_objs]], check=True)

    # Aggregate undefined symbols across archive objects (incl. weak undefined n_type=0x41).
    defined_all, undef_all, weak_undef_all = set(), set(), set()
    for o in all_objs:
        mo = macho_parse(o.read_bytes())
        for s in mo['symbols']:
            ntype = s['type']
            if (ntype & 0x0e) in (0x0e, 0x02):  # N_SECT or N_ABS
                defined_all.add(s['name'])
            elif (ntype & 0x0e) == 0:  # N_UNDF
                undef_all.add(s['name'])
                if ntype & 0x40:
                    weak_undef_all.add(s['name'])
    remaining_undef = sorted(undef_all - defined_all)
    remaining_weak_undef = sorted(weak_undef_all - defined_all)

    # Compare against OPD2405 native kernel defined symbols (read-only Mach-O parse).
    native_defined = set()
    native_macho = tree / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/mach.development.bcm2837.unstripped.noctf'
    if native_macho.is_file():
        for s in macho_parse(native_macho.read_bytes())['symbols']:
            if (s['type'] & 0x0e) in (0x0e, 0x02):
                native_defined.add(s['name'])
    unresolved_after_native = [n for n in remaining_undef if n not in native_defined] if native_defined else []

    # Detect strong global symbol collisions between our archive objects and with native kernel.
    from collections import Counter
    global_defined_counts = Counter()
    for o in all_objs:
        for s in macho_parse(o.read_bytes())['symbols']:
            if (s['type'] & 0x0e) in (0x0e, 0x02) and (s['type'] & 0x01):  # external defined
                global_defined_counts[s['name']] += 1
    duplicate_defs_internal = sorted(n for n, c in global_defined_counts.items() if c > 1)
    collisions_with_native = sorted(n for n in global_defined_counts if n in native_defined) if native_defined else []
    if duplicate_defs_internal:
        raise SystemExit(f'Duplicate global definitions inside archive: {duplicate_defs_internal}')
    if collisions_with_native:
        raise SystemExit(f'Global definitions collide with native kernel symbols: {collisions_with_native}')

    # llvm-nm symbol dump for the record.
    nm_tool = shutil.which('llvm-nm') or '/usr/bin/llvm-nm'
    nm_all = subprocess.run([nm_tool, '-m', str(archive)], capture_output=True, text=True).stdout
    (out / 'llvm-nm-all.txt').write_text(nm_all)
    (out / 'undefined_symbols.txt').write_text('\n'.join(remaining_undef) + '\n')
    (out / 'undefined_imports.json').write_text(json.dumps({
        'archive': str(archive),
        'undefined_total': len(remaining_undef),
        'undefined_symbols': remaining_undef,
        'weak_undefined_remaining': remaining_weak_undef,
        'satisfied_by_opd_bindings_or_addresses': [n for n in remaining_undef if n in bindings],
        'satisfied_by_native_kernel': [n for n in remaining_undef if n in native_defined],
        'unresolved_after_native_and_bindings': unresolved_after_native,
    }, indent=2) + '\n')

    report = {
        'archive': str(archive),
        'archive_size': archive.stat().st_size,
        'archive_sha256': sha256_file(archive),
        'objects': [str(x) for x in all_objs],
        'source_sha256': {p.name: sha256_file(p) for p in [*sources, header_path]},
        'instance_size': abi['instance_size'],
        'virtual_entries': len(slots),
        'owned_entries': owned,
        'inherited_native_entries_count': len(native),
        'pure_slots': sorted(pure),
        'original_binding_count': len(bindings),
        'collection_slide': hex(collection_slide),
        'kernelcache_sha256': kc_sha,
        'kernelcache_matches_fixture': kc_match,
        'postprocess': post_info,
        'undefined_total': len(remaining_undef),
        'weak_undefined_remaining': remaining_weak_undef,
        'unresolved_after_native_and_bindings': unresolved_after_native,
        'native_macho_checked': native_macho.is_file(),
        'duplicate_definitions_internal': duplicate_defs_internal,
        'collisions_with_native_kernel': collisions_with_native,
    }
    (out / 'build-report.json').write_text(json.dumps(report, indent=2) + '\n')
    print(f'Wrote {archive} ({archive.stat().st_size} B), owned vtable slots={len(owned)}, '
          f'original bindings={len(bindings)}, undefined={len(remaining_undef)}, '
          f'weak_undef={len(remaining_weak_undef)}, unresolved_after_native={len(unresolved_after_native)}')
    if unresolved_after_native:
        print('WARNING unresolved after native+bindings:', unresolved_after_native[:40])
    return 0


if __name__ == '__main__':
    sys.exit(main())
