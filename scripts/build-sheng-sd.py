#!/usr/bin/env python3
"""Build ShengSd (drivers/ShengSd/ShengSd.cpp, SM8250 SDCC2 probe-only v1) for iPadOS 17.7.11 (21H461).

ShengSd is an ordinary IOService subclass compiled with the kernel's C++ recipe
(IOPlatformExpert.cpo.json), the same way LegacyDisplayProbe.cpp is. Unlike the late.o drivers
(QcomDwc3/HID), it keeps its __mod_init_func section: its metaclass registers at load like
NativeUfs does, and the matching personality (XNU_SHENG_SD) lives in KernelConfigTables.cpp.

The object is archived into build/sheng-sd/libShengSd.a, which configs/gts7lwifi_defconfig
force-loads. A compile failure archives an empty library instead of failing the board build:
the driver is probe-only and nothing in the kernel depends on its symbols yet.

usage: build-sheng-sd.py [--out DIR]   (default: <tree>/build/sheng-sd)
"""
import argparse
import json
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def run(cmd, **kw):
    return subprocess.check_output([str(x) for x in cmd], timeout=180, **kw)


def require(value, why):
    if not value:
        raise SystemExit('build-sheng-sd: ' + why)


def empty_archive(out, why):
    archive = out / 'libShengSd.a'
    archive.unlink(missing_ok=True)
    run([shutil.which('llvm-ar') or 'llvm-ar', 'rcs', archive])
    print(f'build-sheng-sd: WARNING: {why}; wrote an empty {archive} (ShengSd does nothing in this kernel)')


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--out', type=Path, default=ROOT / 'build/sheng-sd')
    a = p.parse_args()
    out = a.out.resolve()
    out.mkdir(parents=True, exist_ok=True)
    try:
        build(out)
    except BaseException as error:  # require() raises SystemExit; a compiler failure CalledProcessError
        if isinstance(error, KeyboardInterrupt):
            raise
        empty_archive(out, str(error) or type(error).__name__)


def build(out):
    # During a board build ROOT is the copied tree, so the recipe sits at ROOT/build/xnu/...; in the
    # repository checkout it sits in the UniXNU out tree of this board (the migration moved it there).
    recipes = [ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json']
    for parent in ROOT.parents:
        recipes.append(parent / 'UniXNU/out/gts7lwifi/ipados-17.7.11-21H461/gts7lwifi/tree/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json')
    recipe = next((p for p in recipes if p.is_file()), recipes[0])
    record = json.loads(recipe.read_text().strip().rstrip(','))
    source = ROOT / 'drivers/ShengSd/ShengSd.cpp'
    require(source.is_file(), 'drivers/ShengSd/ShengSd.cpp not found')
    obj = out / 'ShengSd.o'
    command, args, i, suppressions = [], record['arguments'], 0, []
    while i < len(args):
        v = args[i]
        if v == record['file']:
            command.append(str(source))
        elif v == '-o':
            command += ['-o', str(obj)]
            i += 1
        elif v in ('-MF', '-MT', '-MJ'):
            i += 1
        elif v == '-Xclang' and args[i + 1].startswith('-W'):
            i += 1
        elif v.startswith('-Wno-'):
            suppressions.append(v)
        elif not v.startswith(('-W', '-DXNU_BOOT_PROGRESS=')):
            command.append(v)
        i += 1
    osfmk = ROOT / '.cache/xnu-work/osfmk'
    if not osfmk.is_dir():
        osfmk = Path(record['directory']).parent.parent.parent.parent / '.cache/xnu-work/osfmk'
    command += ['-mgeneral-regs-only', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter',
                '-Wno-unnecessary-virtual-specifier', '-Wno-c99-designator',
                '-Wno-deprecated-enum-enum-conversion',
                '-I', str(record['directory']), '-I', str(osfmk),
                '-I', str(source.parent)] + suppressions
    run(command, cwd=record['directory'])
    archive = out / 'libShengSd.a'
    archive.unlink(missing_ok=True)
    run([shutil.which('llvm-ar') or 'llvm-ar', 'rcs', archive, obj])
    (out / 'build-report.json').write_text(json.dumps({
        'source': str(source.relative_to(ROOT)),
        'object': obj.name,
        'compile_command': command,
    }, indent=2) + '\n')
    print(f'build-sheng-sd: PASS {obj} -> {archive}')


if __name__ == '__main__':
    main()
