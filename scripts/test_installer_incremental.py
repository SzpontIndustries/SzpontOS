#!/usr/bin/env python3
"""Exercise the installer Makefile and compiler-generated dependencies without a sysroot."""

import os
from pathlib import Path
import shutil
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[1]
SOURCE = Path('userland/szpontinstall')
CORE = Path('userland/lib/libszpontinstall')
TEST = Path('userland/test')
ENGINE = Path('build/rootfs/lib/libszpontinstall.so')
CLI = Path('build/rootfs/usr/bin/szpontinstall')
BLOCK = Path('build/rootfs/usr/tbin/blockcheck')
GUI = Path('build/rootfs/usr/bin/szpontinstall-gui')
GUI_OBJECTS = {'InstallerWindow', 'install_gui', 'install_gui_controller'}

# Keep the recipe's dependency flags and real preprocessor; only the output
# timestamps matter for links. The GUI recipe also queries two CRT paths.
DRIVER = r'''#!/bin/sh
case "$1" in -print-file-name=*) exit 0;; esac
for out do :; done  # All recipes end with -o $@.
case " $* " in
    *' -c '*) exec cc -E -MT "$out" "$@";;
    *) touch "$out";;
esac
'''


def prepare(root, desktop):
    files = [Path('config.mk'), SOURCE / 'Makefile', TEST / 'blockcheck.c', TEST / 'Makefile',
             TEST / 'profile.mk', CORE.parent / 'frameworks.mk', CORE.parent / 'headers.mk']
    for directory in (SOURCE, Path('userland')):
        files.extend(p.relative_to(ROOT) for p in (ROOT / directory).glob('*.h'))
    for pattern in ('*.c', '*.cpp'):
        files.extend(p.relative_to(ROOT) for p in (ROOT / SOURCE).glob(pattern)
                     if desktop or p.stem not in GUI_OBJECTS)
    for path in files:
        (root / path).parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(ROOT / path, root / path)
    for directory in ('libc/include', 'kernel/include/uapi', CORE, 'userland/lib/libszpontaccounts',
                      'userland/lib/libszpontsession'):
        shutil.copytree(ROOT / directory, root / directory)

    prerequisites = ['sysroot/.sysroot_installed', 'libc/crt0.o',
                     'rootfs/lib/libc.so', 'rootfs/lib/libm.so']
    if desktop:
        prerequisites += ['libc/crti.o', 'libc/crtn.o', 'rootfs/usr/lib/libstdc++.so',
                          'rootfs/usr/lib/libszpontui.so']
        prerequisites += ['sysroot/usr/include/' + name for name in (
            'X11/Xlib.h', 'X11/keysym.h', 'SzpontUI/SzpontUI.hpp', 'SzpontUI/Platform/X11Backend.hpp',
            'cstdio', 'cstdlib')]
    for name in prerequisites:
        path = root / 'build' / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.touch()
    (root / 'driver').write_text(DRIVER)
    for path in root.rglob('*'):
        if path.is_file():
            os.utime(path, (100, 100))


def check(root, profile):
    desktop = profile == 'desktop'
    prepare(root, desktop)
    driver = f'sh {root}/driver'
    command = ['make', '-j8', f'PROFILE={profile}', f'ROOT_DIR={root}',
               f'CC={driver}', f'CXX={driver}', f'LD={driver}', 'TOOLCHAIN_TYPE=gcc',
               f'USER_CXXFLAGS=-ffreestanding -nostdinc++ -I{root}/libc/include -I{root}/build/sysroot/usr/include']
    # Do not inherit command-line overrides (especially output paths) from make.
    env = {'PATH': os.environ['PATH'], 'TMPDIR': str(root)}
    programs = {ENGINE, CLI, BLOCK} | ({GUI} if desktop else set())
    sources = {p.name: p.relative_to(root) for d in (SOURCE, CORE / 'src', CORE / 'include/SzpontInstall', TEST)
               for p in (root / d).iterdir()}
    objects = {p.stem for p in sources.values() if p.suffix == '.c'}
    if desktop:
        objects.add('InstallerWindow')

    def build(change, rebuilt, linked):
        label = f'{profile}: {change or "no changes"}'
        for directory, target in ((SOURCE, 'all'), (TEST, str(root / BLOCK))):
            result = subprocess.run(command + [target], cwd=root / directory, env=env, text=True,
                                    stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
            if result.returncode:
                raise SystemExit(f'FAIL {label}\n{result.stdout}')
        expected = linked | {Path('build') / p.with_suffix('.o') for p in sources.values()
                             if p.stem in rebuilt and p.suffix in ('.c', '.cpp')}
        actual = {p.relative_to(root) for d in (SOURCE, CORE / 'src', CORE / 'include/SzpontInstall', TEST)
                  for p in (root / 'build' / d).glob('*.o')}
        actual |= {p for p in programs | {GUI} if (root / p).is_file()}
        changed = {p for p in actual if (root / p).stat().st_mtime > 200}
        if changed != expected:
            raise SystemExit(f'FAIL {label}: missing={sorted(p.name for p in expected - changed)} '
                             f'unexpected={sorted(p.name for p in changed - expected)}')
        print(f'PASS {label}')
        # Place products between old inputs and the next edit, without sleeps
        # or future timestamps. Equal times are intentional for link inputs.
        for path in (root / 'build').rglob('*'):
            if path.is_file():
                os.utime(path, (200, 200))

    def edit(name, rebuilt, linked):
        path = root / sources[name]
        os.utime(path, (300, 300))
        build(name, rebuilt, linked)
        os.utime(path, (100, 100))

    build('clean build', objects, programs)
    build(None, set(), set())
    (root / BLOCK).unlink()
    build('missing blockcheck', set(), {BLOCK})
    edit('install_gpt.h', objects - {'install_config'}, programs)
    edit('install_preview.h', {'install_preview', 'install_progress', 'szpontinstall',
                               'install_interactive', 'InstallerWindow',
                               'install_gui', 'install_gui_controller'} & objects, programs)
    edit('install_preview.c', {'install_preview'}, programs)
    edit('szpontinstall.c', {'szpontinstall'}, {CLI})
    edit('blockcheck.c', {'blockcheck'}, {BLOCK})
    if desktop:
        edit('install_gui.c', {'install_gui'}, {GUI})
        edit('install_gui_widgets.h', {'InstallerWindow'}, {GUI})
        edit('InstallerWindow.cpp', {'InstallerWindow'}, {GUI})
    build(None, set(), set())


if __name__ == '__main__':
    for profile in ('cli', 'desktop'):
        with tempfile.TemporaryDirectory(prefix='installer-make-') as tmp:
            check(Path(tmp).resolve(), profile)
