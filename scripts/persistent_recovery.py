"""Guard the installed disk across live reentry and private NVRAM recovery."""
from contextlib import contextmanager
from os.path import samestat
import stat

from disk_test import require
from image_integrity import fingerprint
from persistent_test_artifacts import SAVED_VARS
import run_installer_qemu as launcher
from test_installer_uefi import check_preflight_disks


def check_missing_nvram(qemu, directory, disks, *, desktop):
    variables = directory / 'OVMF_VARS.fd'
    saved = variables.rename(directory / SAVED_VARS)
    original = saved.stat()
    entries = set(directory.iterdir())
    try:
        launcher.qemu_command(qemu, directory, None, desktop=desktop)
    except SystemExit as exc:
        require(str(exc).startswith(f'Missing private OVMF variables: {variables}.'),
                f'unexpected installed refusal: {exc}')
    else:
        raise RuntimeError('installed accepted missing NVRAM')
    require(set(directory.iterdir()) == entries, 'installed changed files with missing NVRAM')
    check_preflight_disks('after installed refusal', disks)
    print('PASS installed refused missing NVRAM, system.raw unchanged', flush=True)
    return original


@contextmanager
def live_revisit(qemu, directory, *, desktop, recover):
    phase = 'recovery-live' if recover else 'live-return'
    profile = 'desktop' if desktop else 'cli'
    image = directory / 'system.raw'
    try:
        disks = [('/dev/sda', image, image.stat().st_size, fingerprint(image))]
        if recover:
            original = check_missing_nvram(qemu, directory, disks, desktop=desktop)
        yield phase, disks
        check_preflight_disks('after shutdown', disks)
        if recover:
            variables = directory / 'OVMF_VARS.fd'
            saved = directory / SAVED_VARS
            fresh = variables.lstat()
            backup = saved.lstat()
            require(samestat(backup, original) and backup.st_size == original.st_size
                    and stat.S_ISREG(fresh.st_mode) and fresh.st_nlink == 1
                    and fresh.st_size == original.st_size and not samestat(fresh, backup),
                    'expected fresh private OVMF variables')
    except Exception as exc:
        raise RuntimeError(f'UEFI {profile} {phase}: {exc}; see {directory / phase}.log') from exc
    print(f'PASS {phase}: existing installation, system.raw unchanged', flush=True)
