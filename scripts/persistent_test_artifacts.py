"""Manage artifacts for one persistent launcher qualification."""
import argparse
from contextlib import contextmanager
import os
from pathlib import Path
import stat
import sys
import tempfile

from run_installer_qemu import locked_directory

SAVED_VARS = 'OVMF_VARS.before-recovery.fd'


def parse_args(description):
    parser = argparse.ArgumentParser(description=description)
    parser.add_argument('iso', type=Path)
    parser.add_argument('--keep-images', action='store_true',
                        help='retain system.raw and all private OVMF variable images even after success')
    args = parser.parse_args()
    args.iso = args.iso.resolve(strict=True)
    return args


@contextmanager
def qualification_artifacts(iso, *, desktop=False, keep_images=False):
    profile = 'Desktop' if desktop else 'CLI'
    directory = Path(tempfile.mkdtemp(prefix=f'persistent-{profile.lower()}-', dir=iso.parent))
    print(f'{profile} artifacts: {directory}', flush=True)
    try:
        with locked_directory(directory, create=False, desktop=desktop) as fd:
            yield directory
            if keep_images:
                return

            # Validate all entries before removing any, relative to the locked directory.
            if not os.path.samestat(os.fstat(fd), directory.lstat()):
                raise RuntimeError(f'Qualification directory changed: {directory}')
            images = ('system.raw', 'OVMF_VARS.fd')
            if not desktop:
                images += (SAVED_VARS,)
            for name in images:
                info = os.stat(name, dir_fd=fd, follow_symlinks=False)
                if not stat.S_ISREG(info.st_mode) or info.st_nlink != 1:
                    raise RuntimeError(f'Refusing to remove linked or non-regular image: {name}')
            for name in images:
                os.unlink(name, dir_fd=fd)
    except BaseException:
        print(f'{profile} qualification failed or interrupted; artifacts: {directory}',
              file=sys.stderr, flush=True)
        raise
