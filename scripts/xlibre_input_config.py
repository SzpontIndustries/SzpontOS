"""Generate the Linux-backend subset of XLibre input driver config.h."""

from pathlib import Path
import re
import subprocess
import sys


def configure(source, libc):
    text = source.read_text()
    init = re.search(r'AC_INIT\(\s*\[([\w.-]+)\],\s*\[(\d+\.\d+\.\d+)\]', text)
    if not init:
        raise SystemExit(f'{source}: expected AC_INIT with a three-part version')
    package, version = init.groups()
    print('#pragma once')
    print(f'#define PACKAGE_NAME "{package}"')
    print(f'#define PACKAGE_VERSION "{version}"')
    for key, value in zip(('MAJOR', 'MINOR', 'PATCHLEVEL'), version.split('.')):
        print(f'#define PACKAGE_VERSION_{key} {int(value)}')
    if 'AC_USE_SYSTEM_EXTENSIONS' in text:
        print('#ifndef _GNU_SOURCE\n#define _GNU_SOURCE 1\n#endif')

    # Check the target's exported functions, never the build host's libc.
    checks = re.findall(r'AC_CHECK_FUNCS\(\[([\w\s]+)\]\)', text)
    if checks:
        symbols = subprocess.check_output(
            ['nm', '-D', '--defined-only', libc], text=True)
        exports = {line.split()[-1] for line in symbols.splitlines() if line.strip()}
        for name in ' '.join(checks).split():
            if name in exports:
                print(f'#define HAVE_{name.upper()} 1')


if __name__ == '__main__':
    configure(Path(sys.argv[1]), sys.argv[2])
