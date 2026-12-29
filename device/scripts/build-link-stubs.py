#!/usr/bin/env python3
import os  # added for portable OPD_WORKSPACE/OPD_SERIAL env configuration
"""Archive the P0 no-op hooks of package/LinkStubs.c for the kernel link (CONFIG_XNU_EXTRA_LD_ARCHIVES).

The macOS 27.3 profile and the ArmCpu component reference symbols owned by components this board
does not select yet; a static kernel link has to resolve every weak_import. The archive is
force-loaded into the kernel link through CONFIG_XNU_EXTRA_LD_ARCHIVES in the defconfig.
"""
import os
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]
out = ROOT / 'build/link-stubs'
out.mkdir(parents=True, exist_ok=True)
source = ROOT / 'kits/opd2405/LinkStubs.c'
if not source.is_file():
    raise SystemExit(f'LinkStubs.c missing: {source}')
arch = os.environ.get('UNIXNU_XNU_ARCH', 'arm64e')
ios = os.environ.get('UNIXNU_IOS_VERSION', '27.0')
obj = out / 'LinkStubs.o'
subprocess.run(['xcrun', '--sdk', 'iphoneos', 'clang', '-target', f'{arch}-apple-ios{ios}', '-arch', arch,
                '-mkernel', '-Os', '-Wall', '-Werror', '-c', str(source), '-o', str(obj)], check=True)
archive = out / 'libLinkStubs.a'
archive.unlink(missing_ok=True)
subprocess.run(['xcrun', 'ar', 'rcs', archive, str(obj)], check=True)
print(archive)
