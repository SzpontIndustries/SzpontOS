#!/usr/bin/env python3
"""Check partition isolation, identifiers and damaged GPTs on disposable disk images."""
import argparse
import errno
import hashlib
import os
from pathlib import Path
import re
import shutil
import shlex
import platform
import struct
import subprocess
import tempfile
import tarfile
import uuid
import zlib

from make_ext2_disk import make_ext2_image
from disk_test import Guest, prepared_gpt, validate_gpt
from test_kernel import require
from uefi_tools import DependencyError, check_tools, executable

MIB = 1024 * 1024


def make_disk(path, scheme, sector, filesystem, size_mib=48):
    with path.open("xb") as disk:
        disk.truncate(size_mib * MIB)
    layout = f"label: {scheme}\nunit: sectors\n\nstart={MIB // sector}, size={8 * MIB // sector}\n"
    layout += f"start={10 * MIB // sector}, size={32 * MIB // sector}\n"
    if scheme == "dos":
        layout += f"start={43 * MIB // sector}, size={MIB // sector}\nstart={45 * MIB // sector}, size={MIB // sector}\n"
    subprocess.run([executable("sfdisk"), "--quiet", "--sector-size", str(sector), path],
                   input=layout, text=True, check=True, stdout=subprocess.DEVNULL)
    with path.open("r+b") as disk, filesystem.open("rb") as source:
        disk.seek(MIB)
        disk.write(b"SZPONT-TEST-DISK\0")
        disk.seek(10 * MIB)
        shutil.copyfileobj(source, disk)
        disk.seek((2 * sector + 128 + 16) if scheme == "gpt" else 440)
        partuuid = str(uuid.UUID(bytes_le=disk.read(16))) if scheme == "gpt" else f"{struct.unpack('<I', disk.read(4))[0]:08x}-02"
    with filesystem.open("rb") as source:
        source.seek(1024 + 104)
        fsuuid = str(uuid.UUID(bytes=source.read(16)))
    return partuuid, fsuuid


def digest(path, offset, length):
    result = hashlib.sha256()
    with path.open("rb") as disk:
        disk.seek(offset)
        while length:
            data = disk.read(min(length, MIB))
            require(data, "short disk read")
            result.update(data)
            length -= len(data)
    return result.hexdigest()


def change_gpt(path, sector, change):
    """Damage independent copies; semantic cases retain valid header/table CRCs."""
    with path.open("r+b") as disk:
        last = path.stat().st_size // sector - 1
        for lba in (1, last):
            disk.seek(lba * sector)
            header = bytearray(disk.read(sector))
            table_lba, count, stride = struct.unpack_from("<QII", header, 72)
            disk.seek(table_lba * sector)
            table = bytearray(disk.read(count * stride))
            if change in ("primary-crc", "both-crc", "backup-crc"):
                if change == "both-crc" or (change == "primary-crc") == (lba == 1):
                    header[16] ^= 1
            elif change in ("primary-table", "both-tables"):
                if change == "both-tables" or lba == 1:
                    table[16] ^= 1
            else:
                if change == "overlap":
                    struct.pack_into("<Q", table, stride + 32, MIB // sector)
                elif change == "outside":
                    struct.pack_into("<Q", table, stride + 40, last)
                elif change == "mismatch" and lba == last:
                    header[56:72] = uuid.uuid4().bytes_le
                elif change == "readonly":
                    struct.pack_into("<Q", table, 48, 1 << 60)
                struct.pack_into("<I", header, 88, zlib.crc32(table))
                struct.pack_into("<I", header, 16, 0)
                struct.pack_into("<I", header, 16, zlib.crc32(header[:92]))
            disk.seek(table_lba * sector)
            disk.write(table)
            disk.seek(lba * sector)
            disk.write(header)


def identifiers(guest, disk, partuuid, fsuuid):
    for selector in (f"PARTUUID={partuuid.upper()}", f"UUID={fsuuid.upper()}"):
        guest.command(f"mount -t ext2 -o ro {selector} /mnt")
        require(f"/dev/{disk}2 on /mnt type ext2 (ro)" in guest.command("mount"), "wrong partition selected")
        require("Witaj w SzpontOS" in guest.command("cat /mnt/test.txt"), "Ext2 partition content")
        guest.command("umount /mnt")


def boot_source_host(work, binary):
    from unittest.mock import patch
    from make_initramfs import ESP_BUDGET, installer_payload

    live = work / 'live'
    boot = live / 'szpontinstall'
    boot.mkdir()
    kernel, loader, rescue, inventory = [boot / name for name in
                                         ('szpontos-kernel', 'BOOTX64.EFI', 'initramfs.tar', 'inventory')]
    kernel.write_bytes(struct.pack('<6s12xH44x', b'\x7fELF\x02\x01', 62) + bytes(range(256)) * 131)
    pe = 17000  # Beyond the first streaming chunk.
    efi = bytearray(pe + 94)
    struct.pack_into('<2s58xI', efi, 0, b'MZ', pe)
    struct.pack_into('<4sH18xH66xH', efi, pe, b'PE\0\0', 0x8664, 0x20b, 10)
    loader.write_bytes(efi)
    with patch('make_initramfs.rescue_archive', lambda root, out: out.write_bytes(bytes(range(256)) * 257)):
        assets = installer_payload(live, kernel, loader)
    rescue.write_bytes(assets[rescue.name])
    valid = assets['inventory']
    inventory.write_bytes(valid)

    def check(reason=None):
        result = subprocess.run([binary, '--verify-source'], cwd=work, text=True, capture_output=True, timeout=5)
        require(result.returncode == (1 if reason else 0) and
                (reason in result.stderr if reason else 'UEFI boot assets verified' in result.stdout),
                f'{reason}: {result.stderr} {result.stdout}')

    def pack(records):
        return struct.pack('<8sII', b'SZBOOT01', 3, zlib.crc32(records)) + records

    check()  # No block tree exists yet.
    records = valid[16:]
    inventory.write_bytes(pack(records[40:] + records[:40]))
    check()
    for bad in (b'!' + valid[1:], valid[:8] + b'\x02' + valid[9:], valid[:-1], valid + b'!',
                valid[:12] + struct.pack('<I', zlib.crc32(records) ^ 1) + records,
                pack(records[:40] + records[:40] + records[80:]), pack(b'?' + records[1:]),
                pack(records[:31] + b'!' + records[32:])):
        inventory.write_bytes(bad)
        check('szpontinstall/inventory:')
    for sizes in ((1, 1, ESP_BUDGET - 4096), (0xffffffff, 1, 1), (0, 1, 1)):
        changed = bytearray(records)
        for i, size in enumerate(sizes):
            struct.pack_into('<I', changed, 40 * i + 32, size)
        inventory.write_bytes(pack(changed))
        check('ESP budget' if sizes[0] else 'zero size')
    for path, offset, reason in ((kernel, 18, 'kernel ELF'), (loader, pe + 92, 'EFI application'),
                                 (loader, 63, 'EFI application')):
        data = bytearray(assets[path.name])
        data[offset] ^= 1
        path.write_bytes(data)
        changed = bytearray(records)
        struct.pack_into('<I', changed, 36 if path == kernel else 76, zlib.crc32(data))
        inventory.write_bytes(pack(changed))
        check(reason)
        path.write_bytes(assets[path.name])
    inventory.write_bytes(valid)
    for path in (kernel, loader, rescue, inventory):
        saved = work / 'saved'
        path.rename(saved)
        check(f'{path.name}:')
        path.symlink_to(saved.resolve())
        check(f'{path.name}:')
        path.unlink()
        path.mkdir()
        check(f'{path.name}:')
        path.rmdir()
        saved.rename(path)
    data = rescue.read_bytes()
    for bad in (b'', data[:-1], data + b'!'):
        rescue.write_bytes(bad)
        check('initramfs.tar: unexpected file type or length')
    rescue.write_bytes(data[:-1] + b'!')
    check('initramfs.tar: asset CRC32 mismatch')
    rescue.write_bytes(data)
    check()
    print('PASS installer source: packaged inventory, ESP budget, file types, checksums and headers', flush=True)


def scan_failures():
    yield 'stale\n', 'stale', 'stale partition table; reboot to rescan'
    yield 'io-error\n', 'io-error', 'partition scan failed (io-error)'
    yield 'incomplete\n', 'incomplete', 'incomplete partition scan'
    for value in (None, '', 'x' * 64, 'gpt\0junk\n', 'unsupported\n'):
        yield value, 'unknown', 'unknown partition table status'


def set_scan_result(path, value):
    if value is None:
        path.unlink()
    else:
        path.write_text(value)


def inspection_cli(work, binary, marker, table):
    from test_installer_uefi import check_verification_summary
    from test_installer_uefi import FILE_RESULTS, INSPECTION_MESSAGES, UNCOMMITTED, verification_hints

    def check(state, *, bad_table=False, io=False, disk='/dev/sda'):
        for option in ('--inspect', '--verify'):
            verify = option == '--verify'
            result = subprocess.run([binary, option, '--disk', disk], cwd=work, text=True,
                                    env=dict(os.environ, TEST_TABLE_IO='1') if io else None,
                                    capture_output=True, timeout=5)
            require(not os.path.lexists(work / 'mountdir'), result)
            require(result.returncode == int(io or (verify and state != 'committed')), result)
            lines = result.stdout.splitlines()
            check_verification_summary(result.stdout, success=verify and result.returncode == 0,
                                       include_esp=False, disk=disk)
            require('Verification passed:' not in result.stderr, result)
            expected = []
            if not verify and not io:
                expected = (['Next step: Back up your data and check /etc, the commit marker and /etc/fstab.']
                            if bad_table or state == 'invalid-etc' else verification_hints(disk))
            hints = [line for line in lines if 'Next step:' in line or '--verify-all' in line]
            require(hints == expected and 'Next step:' not in result.stderr and '--verify-all' not in result.stderr, result)
            profiles = [line for line in lines if 'File comparison profile:' in line]
            require(profiles == (['File comparison profile: cli'] if verify else []), result)
            if io:
                require('cannot safely read Ext2 installation metadata' in result.stderr and
                        not any(line.startswith((f'{disk}:', 'Inconsistent metadata:')) for line in lines), result)
            else:
                primary = UNCOMMITTED if verify and state == 'interrupted' else INSPECTION_MESSAGES[state]
                expected = [f'{disk}: {primary}']
                if state == 'invalid-commit' and bad_table:
                    expected.append(INSPECTION_MESSAGES['invalid-fstab'])
                require(not result.stderr and [line for line in lines if line.startswith(
                    (f'{disk}:', 'Inconsistent metadata:'))] == expected, result)
            reason = 'File comparison requires a matching root entry in /etc/fstab.'
            require(lines.count(reason) == int(verify and bad_table), result)
            compare = verify and not (bad_table or io or state == 'invalid-etc')
            for prefix in ('Verifying ', 'Verified:'):
                require(sum(line.startswith(prefix) for line in lines) == int(compare), result)
            summaries = [line for line in lines if line in FILE_RESULTS.values()]
            expected = [FILE_RESULTS['match' if compare else 'unchecked']] if verify and not io else []
            require(summaries == expected, result)

    block = work / 'block'
    other = block / 'sdb'
    shutil.copytree(block / 'sda', other)
    for layout, diagnosis in [('unrecognized', 'No recognized partition table; disk contents unknown.'),
                              ('mbr', 'No matching SzpontOS GPT layout.'), ('stale', None)]:
        (other / 'partition_table').write_text(layout + '\n')
        result = subprocess.run([binary, '--inspect', '--disk', '/dev/sdb'], cwd=work, text=True,
                                env=dict(os.environ, TEST_NO_MOUNT='1'), capture_output=True, timeout=5)
        require(result.returncode == int(diagnosis is None) and 'Next step:' not in result.stderr, result)
        expected = ['Next step: Identify the disk contents and back up your data.'] if diagnosis else []
        require([line for line in result.stdout.splitlines() if 'Next step:' in line] == expected and
                '--verify-all' not in result.stdout + result.stderr, result)
        if diagnosis:
            require(f'/dev/sdb: {diagnosis}' in result.stdout.splitlines(), result)
    for partial in (False, True):
        if partial:
            child = block / 'sdb1'
            shutil.copytree(block / 'sda1', child)
            (child / 'parent').write_text('sdb\n')
            (child / 'partuuid').write_text(f'{uuid.UUID(int=3)}\n')
        for value, _, reason in scan_failures():
            set_scan_result(other / 'partition_table', value)
            for option in ('--inspect', '--verify', '--verify-esp', '--verify-all'):
                result = subprocess.run([binary, option, '--disk', '/dev/sda'], cwd=work, text=True,
                                        env=dict(os.environ, TEST_NO_MOUNT='1', TEST_INVENTORY_PATH='/dev/sdb'),
                                        capture_output=True, timeout=5)
                diagnostic = f'szpontinstall: /dev/sda: cannot establish partition identity: {reason}: /dev/sdb'
                require(result.returncode == 1 and diagnostic in result.stderr.splitlines()
                        and 'Next step:' not in result.stdout and not os.path.lexists(work / 'mountdir'), result)
    (other / 'partition_table').write_text('gpt\n')
    root_id = block / 'sda2/partuuid'
    esp_id = block / 'sda1/partuuid'
    saved_root, saved_esp = root_id.read_bytes(), esp_id.read_bytes()
    guid = 'abcd1234-5678-4abc-8def-0123456789ab'
    root_id.write_text(guid + '\n')

    def refused(conflict=None, extra=0, reason='ambiguous root PARTUUID'):
        env = dict(os.environ, TEST_NO_MOUNT='1')
        if conflict:
            env.update(TEST_ROOT_CONFLICT=conflict, TEST_ROOT_EXTRA=str(extra))
        for option in ('--inspect', '--verify', '--verify-esp', '--verify-all'):
            result = subprocess.run([binary, option, '--disk', '/dev/sda'], cwd=work, text=True,
                                    env=env, capture_output=True, timeout=5)
            require(result.returncode == 1 and reason in result.stderr and
                    'Verifying ' not in result.stdout and not os.path.lexists(work / 'mountdir'), result)
            if conflict:
                require(f'PARTUUID={guid}: expected /dev/sda2, also found on {conflict}' in result.stderr and
                        ('additional matches:' in result.stderr) == bool(extra) and
                        (not extra or f'additional matches: {extra}' in result.stderr) and
                        all(text in result.stderr for text in ('Cannot uniquely select root', 'szpontinstall --list',
                                                              'powered off', 'disconnect', 'retry')), result)
            else:
                require('ambiguous root PARTUUID' not in result.stderr, result)

    esp_id.write_text(guid.upper() + '\n')
    refused('/dev/sda1')
    esp_id.write_bytes(saved_esp)
    (child / 'partuuid').write_text(guid.upper() + '\n')
    refused('/dev/sdb1')
    esp_id.write_text(guid + '\n')
    refused('/dev/sda1', extra=1)
    for attr, value, reason in [('sda/mounted', '1', 'disk or child partition is mounted'),
                                ('sda/partition_table', 'stale', 'stale partition table'),
                                ('sda2/partuuid', 'broken', 'cannot establish partition identity')]:
        path = block / attr
        saved = path.read_bytes()
        path.write_text(value + '\n')
        refused(reason=reason)
        path.write_bytes(saved)
    root_id.write_bytes(saved_root)
    esp_id.write_bytes(saved_esp)
    shutil.rmtree(child)
    for name in ('sdb', 'sda'):
        for number in (1, 2):
            (block / f'sda{number}/parent').write_text(name + '\n')
        if name == 'sdb':
            check('committed', disk='/dev/sdb')
    shutil.rmtree(other)

    good_marker, good_table = marker.read_bytes(), table.read_bytes()
    for commit, state in ((good_marker, 'committed'), (None, 'interrupted'), (b'broken\n', 'invalid-commit')):
        if commit is None:
            marker.unlink()
        else:
            marker.write_bytes(commit)
            marker.chmod(0o644)
        check(state)
        table.unlink()
        primary = state if state == 'invalid-commit' else 'invalid-fstab'
        check(primary, bad_table=True)
        table.write_bytes(good_table.replace(b'ext2', b'ext4'))
        table.chmod(0o644)
        check(primary, bad_table=True)
        table.write_bytes(good_table)
    # A malformed marker must not leak into an inconclusive diagnosis.
    check(None, io=True)
    marker.parent.chmod(0o775)
    check('invalid-etc')
    marker.parent.chmod(0o755)
    marker.write_bytes(good_marker)

    result = subprocess.run([binary, '--verify', '--disk', '/dev/sda', '--profile', 'desktop'],
                            cwd=work, text=True, capture_output=True, timeout=5)
    require(result.returncode == 1 and 'desktop profile unavailable' in result.stderr, result)
    require('Verification passed:' not in result.stdout + result.stderr, result)
    require([line for line in result.stdout.splitlines() if 'File comparison profile:' in line] ==
            ['File comparison profile: desktop'], result)


def fresh_install_disk(work):
    disk = work / 'block/sda'
    (disk / 'queue').mkdir(parents=True)
    for key, value in {'size': 8706 * 2048, 'queue/logical_block_size': 512, 'ro': 0,
                       'mounted': 0, 'partition_table': 'unrecognized'}.items():
        (disk / key).write_text(f'{value}\n')
    return disk


def profile_arguments_host(work, binary):
    # Before creating block/ or live/: neither help nor argument errors need a disk or ISO.
    def run(*args):
        return subprocess.run([binary, *args], cwd=work, text=True, capture_output=True, timeout=5)

    help_result = run('--help')
    text = help_result.stdout
    require(help_result.returncode == 0 and not help_result.stderr and 'Exit: 0' in text, help_result)
    for phrase in ('Default profile: cli', 'Desktop requires the full ISO',
                   '--interactive prompts for a profile unless you specify --profile'):
        require(phrase in text, help_result)

    disk = ('--disk', '/dev/sdX')
    erase = (*disk, '--confirm-erase', '/dev/sdX')
    supported = [('--verify-source',), ('--verify', *disk), ('--verify-all', *disk),
                 ('--preflight', *disk), ('--deploy', *erase), ('--install', *erase), ('--interactive',)]
    unsupported = [('--dry-run', *disk), ('--inspect', *disk), ('--verify-esp', *disk),
                   ('--write-gpt', *erase), ('--prepare-disk', *erase)]
    lines = [line.strip() for line in text.splitlines() if 'szpontinstall ' in line]
    suffix = ' [--profile cli|desktop]'
    require('Usage: szpontinstall [--list] [--disk /dev/sdX] | --help' in lines, text)
    for args in supported + unsupported:
        expected = 'szpontinstall ' + ' '.join(args) + (suffix if args in supported else '')
        require(lines.count(expected) == 1, f'{expected}: {lines}')
    require(text.count(suffix) == len(supported), text)

    def reject(args, message):
        result = run(*args)
        require(result.returncode == 2 and not result.stdout and
                result.stderr == f'szpontinstall: {message}\n', result)

    install = ('--install', *erase)
    choices = 'use --profile cli or --profile desktop'
    for tail in [(), ('',), ('--verify-source',)]:
        reject((*install, '--profile', *tail), f'missing value for --profile; {choices}')
    reject((*install, '--profile', 'unknown'), f"unknown profile 'unknown'; {choices}")
    for value in ('cli', 'desktop'):
        reject(('--profile', 'cli', *install, '--profile', value), 'duplicate --profile; specify it only once')
    for args in unsupported + [(), ('--list',), ('--help',), disk]:
        reject((*args, '--profile', 'desktop'),
               '--profile is not supported in this mode; remove --profile and its value')


def deployment_host(folder, binary):
    from make_initramfs import deployment_manifest
    from rescue_archive import fix_ownership
    from test_installer_payload import (BOOT_CASES, BOOT_PATHS, LIBRARY_CASES, MAX_PATH, MOUNT_DIRS,
                                        add_library_targets, depth_cases, invalid_manifests,
                                        library_metadata_cases)
    work = folder / 'deploy-host'
    profile_arguments_host(work, binary)
    live = work / 'live'
    for name in (*MOUNT_DIRS, 'bin', 'etc', 'lib', MAX_PATH):
        (live / name).mkdir(parents=True, exist_ok=True)
    for name in ('bin/init', 'bin/login', 'bin/sh', 'lib/ld-szpontos-x86-64.so.1', 'lib/libc.so', 'lib/libm.so', 'lib/libszpontaccounts.so', 'lib/libszpontinstall.so',
                 'etc/rc', 'etc/ttys', 'tmp/session'):
        (live / name).write_bytes(bytes(range(256)) * 131)
        (live / name).chmod(0o751)
    for name in BOOT_PATHS:
        (live / name).chmod(0o755)  # Both inspection copies must match the archived modes.
    (live / 'lib/libpthread.so').symlink_to('libc.so')
    add_library_targets(live)
    def boot_member(name):
        return name in BOOT_PATHS + ('lib', 'usr', 'usr/lib', 'usr/lib/runtime.1') or name.startswith('lib/')

    for path in live.rglob('*'):
        if boot_member(str(path.relative_to(live))) and not path.is_symlink() and path.is_dir():
            path.chmod(0o755)
    (live / 'etc/fstab').write_text('/dev/live /home ext2 ro 0 0\n')
    (live / 'etc/szpontinstall.commit').write_text('stale\n')
    manifest = live / 'etc/szpontinstall.manifest'
    with tarfile.open(work / 'live.tar', 'w') as archive:
        for path in live.iterdir():
            archive.add(path, arcname=path.name, filter=lambda info: fix_ownership(info)
                        if boot_member(info.name) else info)
        members = archive.getmembers()
        for name in BOOT_PATHS:
            info = archive.getmember(name)
            require((info.uid, info.gid, info.mode) == (0, 0, 0o755), f'archive /{name} metadata')
        original = deployment_manifest(live, members)
        require(b'etc/szpontinstall.commit' not in original, 'live commit included in manifest')
        manifest.write_bytes(original)
    boot_source_host(work, binary)
    disk = fresh_install_disk(work)
    args = ('--install', '--disk', '/dev/sda', '--confirm-erase', '/dev/sda')
    preflight = ('--preflight', '--disk', '/dev/sda')
    for invalid in (('--inspect',), ('--inspect', *args[1:]), ('--inspect', *preflight),
                    ('--verify',), ('--verify', *args[1:]), ('--verify', '--inspect', *args[1:3]),
                    ('--verify-esp',), ('--verify-esp', *args[1:]), ('--verify-esp', '--verify', *args[1:3]),
                    ('--verify-all',), ('--verify-all', *args[1:]), ('--verify-all', '--verify-esp', *args[1:3]),
                    args[:3], args[:-1] + ('/dev/SDA',), (*args, '--deploy'), (*args, '--install'),
                    (*args[:-1], '/dev/sdb', '--profile', 'desktop'), (*preflight, '--profile', 'unknown'),
                    (*preflight, '--profile', 'cli', '--profile', 'desktop'), ('--list', '--profile', 'cli'),
                    preflight[:1], (*preflight, *args[3:]), (*preflight, '--install')):
        result = subprocess.run([binary, *invalid], cwd=work, capture_output=True, timeout=5)
        require(result.returncode == 2, f'accepted {invalid}')
    # The hosted CLI asserts that no target open occurs, even on success.
    def check_preflight(reason=None):
        result = subprocess.run([binary, *preflight], cwd=work, text=True, capture_output=True, timeout=5)
        if reason:
            require(result.returncode == 1 and reason in result.stderr and 'Installation ready' not in result.stdout, result)
        else:
            require(result.returncode == 0 and 'Installation ready' in result.stdout, result)

    check_preflight()
    subprocess.run([binary, 'preview-tests'], cwd=work, check=True, timeout=5)
    for attr, value, expected in (('size', '2048', 'insufficient capacity'),
                                  ('partition_table', 'stale', 'Incomplete inventory')):
        previous = (disk / attr).read_text()
        (disk / attr).write_text(value + '\n')
        result = subprocess.run([binary, 'preview-check'], cwd=work, check=True, timeout=5,
                                text=True, capture_output=True)
        require(expected in result.stdout, result)
        (disk / attr).write_text(previous)
    mountpoint = work / 'mountdir'
    require(not os.path.lexists(mountpoint), 'preflight created mountpoint')

    def wizard_refused(answers, reason, **fault):
        result = subprocess.run([binary, '--interactive'], cwd=work, input=answers, text=True,
                                capture_output=True, timeout=5, env={**os.environ, **fault})
        output = result.stdout + result.stderr
        require(result.returncode == 1 and reason in output and not any(marker in output for marker in
                ('Disk writes started', 'partially modified', 'Recovery (profile:', '--inspect', '--verify-all',
                 'GPT: writing', 'Installation complete.')), result)
        if 'failed at' in output:
            require('Disk writes did not start; disk was not modified.' in output, result)

    wizard_refused('q\n', 'Installation cancelled.')
    wizard_refused('1\n1\n/dev/sdb\n', 'Confirmation did not match')
    wizard_refused('1\n1\n', 'failed at Checking target availability', TEST_INSPECT_ERROR='1')
    (work / 'pending').write_text('changed model\n')
    wizard_refused('1\n1\n/dev/sda\n', 'disk inventory changed', TEST_WIZARD_CHANGE='1')
    (disk / 'model').unlink()

    for command in (('--verify-source',), preflight, args):
        unavailable = subprocess.run([binary, *command, '--profile', 'desktop'], cwd=work, text=True,
                                     capture_output=True, timeout=5)
        require(unavailable.returncode == 1 and
                'desktop profile unavailable; use the full ISO' in unavailable.stderr and
                'usr/bin/startx: missing or invalid desktop executable' in unavailable.stderr, unavailable)
        require(not any(stage in unavailable.stdout for stage in
                        ('GPT: writing', 'FAT32: formatting', 'Ext2: formatting', 'Deploying ')), unavailable)
        require(not os.path.lexists(mountpoint), f'{command}: desktop refusal left mountpoint')
    for command in (preflight, args, ('--deploy', *args[1:])):
        def refused(reason, **fault):
            result = subprocess.run([binary, *command], cwd=work, env={**os.environ, **fault},
                                    text=True, capture_output=True, timeout=5)
            require(result.returncode == 1 and reason in result.stderr and 'GPT: writing' not in result.stdout, result)

        refused('cannot inspect private mountpoint', TEST_INSPECT_ERROR='1')
        require(not os.path.lexists(mountpoint), 'created mountpoint after inspection failure')
        if command != preflight:
            refused('create private mountpoint', TEST_MKDIR_RACE='1')
            mountpoint.rmdir()  # The competing creator still owns this directory.
        mountpoint.mkdir()
        sentinel = mountpoint / 'keep'
        sentinel.write_bytes(b'keep')
        refused('private mountpoint already exists')
        require(sentinel.read_bytes() == b'keep', 'changed existing directory contents')
        sentinel.unlink()
        mountpoint.rmdir()
        mountpoint.write_bytes(b'keep')
        refused('private mountpoint already exists')
        require(mountpoint.read_bytes() == b'keep', 'changed existing file')
        mountpoint.unlink()
        for link in ('live', 'missing'):
            mountpoint.symlink_to(link)
            refused('private mountpoint already exists')
            require(os.readlink(mountpoint) == link, 'changed existing symlink')
            mountpoint.unlink()
    for key, reason in [('ro', 'read-only disk'), ('mounted', 'is mounted')]:
        (disk / key).write_text('1\n')
        check_preflight(reason)
        (disk / key).write_text('0\n')
    loader = live / 'szpontinstall/BOOTX64.EFI'
    loader.rename(work / 'loader')
    check_preflight('UEFI boot source verification failed')
    (work / 'loader').rename(loader)
    child = work / 'block/sda1'
    child.mkdir()
    (disk / 'partition_table').write_text('mbr\n')
    (child / 'parent').write_text('sda\n')
    check_preflight('existing partition nodes')
    result = subprocess.run([binary, *args], cwd=work, text=True, capture_output=True, timeout=5)
    require(result.returncode == 1 and 'fresh disk' in result.stderr, result.stderr)
    shutil.rmtree(child)
    (disk / 'partition_table').write_text('unrecognized\n')

    install_commands = (preflight, args, ('--deploy', *args[1:]))

    def inventory_refused(reason, device=''):
        if device:
            reason += f': {device}'
        for command in install_commands:
            result = subprocess.run([binary, *command], cwd=work, text=True, capture_output=True, timeout=5,
                                    env=dict(os.environ, TEST_INVENTORY_PATH=device))
            summary = 'no disk changes made' if command == preflight else 'disk was not modified'
            require(result.returncode == 1 and reason in result.stderr and summary in result.stderr
                    and 'bad name' not in result.stderr + result.stdout
                    and 'Verifying live' not in result.stdout and 'GPT: writing' not in result.stdout
                    and not os.path.lexists(mountpoint), result)

    invalid = work / 'block/bad name'
    invalid.mkdir()
    inventory_refused('cannot enumerate')
    invalid.rmdir()
    neighbor = work / 'block/sdc'
    shutil.copytree(disk, neighbor)
    check_preflight()
    table = neighbor / 'partition_table'

    image = work / 'target.img'
    with image.open('xb') as target:
        target.write(b'preserve target')
        target.truncate(8706 * MIB)
    before = sparse_digest(image)

    def gui_refusal(reason):
        subprocess.run([binary, 'gui-refusal', reason], cwd=work, check=True, timeout=5)
        (work / 'gui.log').unlink()
        require(sparse_digest(image) == before, reason)

    mountpoint.mkdir()
    gui_refusal('mountpoint')
    mountpoint.rmdir()
    for value, reason in [('1', 'mounted'), ('2', 'unknown')]:
        (neighbor / 'mounted').write_text(value + '\n')
        gui_refusal(reason)
    (neighbor / 'mounted').write_text('0\n')
    table.write_text('mbr\n')
    child = work / 'block/sdc1'
    (child / 'queue').mkdir(parents=True)
    for key, value in {'parent': 'sdc', 'partition': 1, 'size': 65536, 'start': 2048,
                       'queue/logical_block_size': 512, 'ro': 0}.items():
        (child / key).write_text(f'{value}\n')
    (child / 'mounted').write_text('1\n')
    gui_refusal('mounted')
    (child / 'mounted').write_text('0\n')
    gui_refusal('partitions')
    shutil.rmtree(child)
    table.write_text('unrecognized\n')

    for case in ('gui-model', 'gui-count'):
        subprocess.run([binary, case], cwd=work, check=True, timeout=10)
        require(sparse_digest(image) == before and not os.path.lexists(mountpoint), case)
        log = work / 'gui.log'
        text = log.read_text()
        require(text.count('/dev/sda Preflight passed') == 3 and
                'private mountpoint /install unavailable' in text and
                'disk inventory changed Disk unchanged. Cleanup: OK.' in text, text)
        log.unlink()
        if case == 'gui-model':
            (disk / 'model').unlink()
        else:
            (work / 'removed-sdc').rename(neighbor)

    def late_refusal(path, value, reason):
        original_value = path.read_bytes()
        reason += f': /dev/{path.parent.name}'
        for command in install_commands:
            env = dict(os.environ, TEST_LATE_NODE=str(path.resolve()))
            if value is None:
                env['TEST_LATE_REMOVE'] = '1'
            else:
                (work / 'pending').write_text(value)
            result = subprocess.run([binary, *command], cwd=work, text=True, capture_output=True, timeout=5,
                                    env=env)
            require(result.returncode == 1 and reason in result.stderr and 'GPT: writing' not in result.stdout
                    and (not path.exists() if value is None else path.read_text() == value)
                    and sparse_digest(image) == before
                    and not os.path.lexists(mountpoint), result)
            path.write_bytes(original_value)

    def scan_refusals():
        original_table = table.read_bytes()
        for value, status, reason in scan_failures():
            set_scan_result(table, value)
            inventory_refused(f'cannot establish partition identity: {reason}', '/dev/sdc')
            listing = subprocess.run([binary, '--list'], cwd=work, text=True, capture_output=True, timeout=5)
            require(listing.returncode == 0 and '/dev/sda ' in listing.stdout
                    and any(line.startswith('/dev/sdc ') and f'partition_table={status} ' in line
                            for line in listing.stdout.splitlines()), listing)
            if status == 'stale':
                require('Partition information is stale; reboot to rescan.' in listing.stdout, listing)
            table.write_bytes(original_table)
            late_refusal(table, value, f'cannot establish partition identity before GPT write: {reason}')

    scan_refusals()
    table.write_text('gpt\n')
    part = work / 'block/sdc1'
    (part / 'queue').mkdir(parents=True)
    for key, value in {'partition': 1, 'start': 2048, 'size': 2048, 'queue/logical_block_size': 512,
                       'ro': 0, 'mounted': 0, 'partuuid': uuid.UUID(int=3)}.items():
        (part / key).write_text(f'{value}\n')
    parent = part / 'parent'
    parent.mkdir()  # EISDIR even when running as root.
    inventory_refused('cannot enumerate')
    listing = subprocess.run([binary, '--list'], cwd=work, text=True, capture_output=True, timeout=5)
    require(listing.returncode == 0 and 'cannot read block/sdc1/parent' in listing.stderr
            and '/dev/sda' in listing.stdout and 'Parent disk unavailable:' in listing.stdout, listing)
    parent.rmdir()
    parent.write_text('missing\n')
    inventory_refused('cannot establish partition identity', '/dev/sdc1')
    parent.write_text('sdc\n')
    check_preflight()
    scan_refusals()
    late_refusal(parent, 'missing\n', 'cannot establish partition identity before GPT write')
    late_refusal(part / 'partuuid', None, 'cannot establish partition identity before GPT write')
    late_refusal(part / 'partuuid', 'ABABABAB-ABAB-4BAB-ABAB-ABABABABABAB\n', 'generated root PARTUUID already in use')
    # Valid identity, but a different adjacent partition since the preview.
    (work / 'pending').write_text(f'{uuid.UUID(int=4)}\n')
    result = subprocess.run([binary, '--pinned'], cwd=work, timeout=5,
                            env=dict(os.environ, TEST_LATE_NODE=str((part / 'partuuid').resolve())))
    require(result.returncode == 1 and sparse_digest(image) == before, 'changed selection reached GPT write')
    (part / 'partuuid').write_text('12345678-01\n')  # MBR ID on GPT.
    inventory_refused('cannot establish partition identity', '/dev/sdc1')
    (part / 'partuuid').unlink()
    inventory_refused('cannot establish partition identity', '/dev/sdc1')
    # Keep this unsigned MBR neighbor through the hosted installation runs.
    (neighbor / 'partition_table').write_text('mbr\n')
    check_preflight()
    # Bypass generator checks while preserving ordering, record layout and CRC.
    record = struct.Struct('<IIHHHc256s104sx')
    rows = list(record.iter_unpack(original[16:]))
    require(any(row[6].rstrip(b'\0') == os.fsencode(MAX_PATH) for row in rows), 'missing boundary path')
    def write_rows(changed):
        body = b''.join(record.pack(*row) for row in sorted(changed, key=lambda row: row[6]))
        manifest.write_bytes(struct.pack('<8sII', b'SZDEP001', len(changed), zlib.crc32(body)) + body)

    def manifest_refused(reason, case):
        for command in install_commands:
            result = subprocess.run([binary, *command], cwd=work, text=True, capture_output=True, timeout=5)
            require(result.returncode == 1 and reason in result.stderr
                    and 'target /dev/sda was not modified' in result.stderr and 'GPT: writing' not in result.stdout
                    and not os.path.lexists(mountpoint) and sparse_digest(image) == before,
                    f'{case}: {result}')

    # CLI-only media use the main manifest; full media select the separate CLI file.
    for target in (manifest, live / 'szpontinstall/cli.manifest'):
        for number in (1, len(rows) // 2 + 1, len(rows)):
            for value in (0x01, 0x80, 0xff):
                body = bytearray(original[16:])  # Repacking with 'x' would clear reserved.
                body[number * record.size - 1] = value
                case = f'{target} record {number} reserved={value:#04x}'
                target.write_bytes(original[:16] + body)
                manifest_refused('invalid header, length or checksum', case)
                target.write_bytes(struct.pack('<8sII', b'SZDEP001', len(rows), zlib.crc32(body)) + body)
                manifest_refused(f'{target.relative_to(live)}: invalid manifest entry {number}: reserved', case)
        target.write_bytes(original)
        check_preflight()
        if target != manifest:
            target.unlink()

    for name, field in ((b'bin/sh', 6), (b'bin/sh', 7), (b'lib/libpthread.so', 7)):
        index = next(i for i, row in enumerate(rows) if row[6].rstrip(b'\0') == name)
        row = rows[index]
        # Hide a byte before the final NUL, or remove termination entirely.
        for malformed in (row[field][:-2] + b'!\0', row[field].replace(b'\0', b'x')):
            changed = rows.copy()
            changed[index] = row[:field] + (malformed,) + row[field + 1:]
            write_rows(changed)
            manifest_refused(f'invalid manifest entry {index + 1}\n', f'{name} field {field}')

    for chain, valid in depth_cases():
        (live / chain[-1]).mkdir(parents=True)
        write_rows(rows + [(0, 0, 0o755, 0, 0, b'd', name.encode(), b'') for name in chain])
        if valid:
            check_preflight()
        else:
            check_preflight('invalid manifest entry')
            result = subprocess.run([binary, *args], cwd=work, text=True, capture_output=True, timeout=5)
            require(result.returncode == 1 and 'invalid manifest entry' in result.stderr
                    and 'was not modified' in result.stderr and 'GPT: writing' not in result.stdout
                    and sparse_digest(image) == before, f'depth {len(chain)}: {result}')
        shutil.rmtree(live / chain[0])
    for name in BOOT_PATHS:
        for mode, uid, gid, reason in BOOT_CASES:
            write_rows([row[:2] + (mode, uid, gid) + row[5:] if row[6].rstrip(b'\0') == name.encode()
                        else row for row in rows])
            if reason is None:
                check_preflight()
                continue
            for command in (('--verify-source',), *install_commands):
                result = subprocess.run([binary, *command], cwd=work, text=True, capture_output=True, timeout=5)
                require(result.returncode == 1 and f'{name}: invalid manifest entry' in result.stderr and
                        'GPT: writing' not in result.stdout and not os.path.lexists(mountpoint) and
                        sparse_digest(image) == before, f'{name} {mode:04o} {uid}:{gid}: {result}')
    library = 'lib/libm.so'
    path = live / library
    path.rename(work / 'saved-library')
    path.symlink_to('dir/runtime.1')
    linked = [row for row in rows if row[6].rstrip(b'\0') != library.encode()]
    linked.append((0, 0, 0o777, 0, 0, b'l', library.encode(), b'dir/runtime.1'))
    for name, mode, uid, gid, reason in library_metadata_cases():
        write_rows([row[:2] + (mode, uid, gid) + row[5:] if row[6].rstrip(b'\0') == name.encode()
                    else row for row in linked])
        if reason is None:
            check_preflight()
            continue
        for command in (('--verify-source',), *install_commands):
            result = subprocess.run([binary, *command], cwd=work, text=True, capture_output=True, timeout=5)
            require(result.returncode == 1 and reason in result.stderr and 'GPT: writing' not in result.stdout
                    and not os.path.lexists(mountpoint) and sparse_digest(image) == before,
                    f'{name} {mode:04o} {uid}:{gid}: {result}')
    path.unlink()
    (work / 'saved-library').rename(path)
    image.unlink()

    for library, target, reason in LIBRARY_CASES:
        path = live / library
        path.rename(work / 'saved-library')
        path.symlink_to(target)
        changed = [row for row in rows if row[6].rstrip(b'\0') != library.encode()]
        changed.append((0, 0, 0o777, 0, 0, b'l', library.encode(), target.encode()))
        write_rows(changed)
        if reason is None:
            check_preflight()
        else:
            for command in (preflight, ('--deploy', *args[1:]), args):
                result = subprocess.run([binary, *command], cwd=work, text=True, capture_output=True, timeout=5)
                require(result.returncode == 1 and library in result.stderr and reason in result.stderr and
                        'target /dev/sda was not modified' in result.stderr and 'GPT: writing' not in result.stdout,
                        result)
        path.unlink()
        (work / 'saved-library').rename(path)

    for remove, additions in invalid_manifests():
        changed = [row for row in rows if os.fsdecode(row[6].rstrip(b'\0')) != remove]
        for name, kind in additions:
            changed.append((0, 0, 0o755, 0, 0, kind.encode(), os.fsencode(name), b'tmp' if kind == 'l' else b''))
        write_rows(changed)
        check_preflight('manifest entry')
        result = subprocess.run([binary, *args], cwd=work, text=True, capture_output=True, timeout=5)
        require(result.returncode == 1 and 'manifest entry' in result.stderr and 'was not modified' in result.stderr,
                f'{remove}, {additions}: {result.stderr}')
    manifest.write_bytes(original)
    for path in (live / 'bin/sh', live / 'szpontinstall/BOOTX64.EFI'):
        data = path.read_bytes()
        path.write_bytes(data[:-1] + bytes([data[-1] ^ 1]))
        result = subprocess.run([binary, *args], cwd=work, text=True, capture_output=True, timeout=5)
        require(result.returncode == 1 and 'was not modified' in result.stderr and path.name in result.stderr,
                result.stderr)
        path.write_bytes(data)
    result = subprocess.run([binary], cwd=work, text=True, capture_output=True, timeout=10)
    require(result.returncode == 0, result.stderr + result.stdout)
    for reason in ('content verification failed', 'type or size differs from manifest',
                   'read failed or unexpected EOF', 'cannot inspect entry'):
        require(f'live/bin/sh: {reason}' in result.stderr, result.stderr)
    require('mountdir: unmount failed; mountpoint retained' in result.stderr, result.stderr)
    for path in ('etc', 'etc/szpontinstall.commit', 'etc/fstab'):
        for reason in ('missing or invalid installation metadata', 'I/O error reading installation metadata'):
            require(f'mountdir/{path}: {reason}' in result.stderr, result.stderr)
    require(result.stderr.count('target /dev/sda was not modified') == 4 and
            result.stdout.count('Verifying live system files') == 5, result.stderr + result.stdout)
    print(result.stdout.splitlines()[-1], flush=True)

    # Compare a read-only GPT disk with the live manifest, then inspect offline.
    (disk / 'partition_table').write_text('gpt\n')
    (disk / 'ro').write_text('1\n')
    for number, start, length in [(1, 1, 512), (2, 513, 8192)]:
        child = work / f'block/sda{number}'
        (child / 'queue').mkdir(parents=True)
        for key, value in {'size': length * 2048, 'start': start * 2048, 'parent': 'sda', 'partition': number,
                           'queue/logical_block_size': 512, 'mounted': 0, 'ro': 1, 'partuuid': uuid.UUID(int=number)}.items():
            (child / key).write_text(f'{value}\n')
    etc = work / 'inspected/etc'
    shutil.copytree(live, etc.parent, symlinks=True, ignore=shutil.ignore_patterns('szpontinstall'))
    (etc.parent / 'home').mkdir(exist_ok=True)
    (etc.parent / 'home/notes').write_text('user data\n')
    (etc / 'fstab').write_text(f'PARTUUID={uuid.UUID(int=2)} / ext2 rw 0 1\n# local settings\n')
    (etc / 'fstab').chmod(0o644)
    marker = etc / 'szpontinstall.commit'
    marker.write_text(f'SZPONTINSTALL 1\nPARTUUID={uuid.UUID(int=2)}\n')
    marker.chmod(0o644)
    inspection_cli(work, binary, marker, etc / 'fstab')
    result = subprocess.run([binary, 'verify-tests'], cwd=work, text=True, capture_output=True, timeout=10)
    require(result.returncode == 0 and 'Installation is uncommitted' in result.stdout and
            'Required files match' in result.stdout and 'mountdir/bin/sh: content verification failed' in result.stderr and
            'mountdir/lib/libpthread.so: symlink verification failed' in result.stderr, result)
    live.rename(work / 'offline')
    result = subprocess.run([binary, 'inspect-tests'], cwd=work, text=True, capture_output=True, timeout=10)
    require(result.returncode == 0 and 'installation commit match' in result.stdout and
            result.stdout.count('Next step:') == 1 and 'Next step:' not in result.stderr, result)
    for number in (1, 2):
        shutil.rmtree(work / f'block/sda{number}')
    (disk / 'partition_table').write_text('unrecognized\n')
    (disk / 'ro').write_text('0\n')
    (work / 'offline').rename(live)


def verify_all_cli(work, image, guid, offset):
    from test_installer_uefi import check_verification_summary

    inspected = work / 'inspected'
    shutil.rmtree(inspected)
    shutil.copytree(work / 'live', inspected, symlinks=True, ignore=shutil.ignore_patterns('szpontinstall'))
    etc = inspected / 'etc'
    (etc / 'fstab').write_text(f'PARTUUID={guid} / ext2 rw 0 1\n')
    (etc / 'szpontinstall.commit').write_text(f'SZPONTINSTALL 1\nPARTUUID={guid}\n')
    for name in ('fstab', 'szpontinstall.commit'):
        (etc / name).chmod(0o644)
    shell = inspected / 'bin/sh'
    good = shell.read_bytes()
    config = 'boot/limine/limine.conf'

    def check(esp, root, reason=None, *, area=None, profile=None):
        env = dict(os.environ, TEST_ESP_IMAGE='missing' if esp == 'error' else str(image),
                   TEST_ESP_RESULT=esp, TEST_ROOT_RESULT=root)
        before = sparse_digest(image), shell.read_bytes()
        args = ['--profile', profile] if profile else []
        result = subprocess.run([work / 'deploy-regression', '--verify-all', '--disk', '/dev/sda', *args],
                                cwd=work, env=env, text=True, capture_output=True, timeout=10)
        require(result.returncode == int(esp != 'match' or root != 'match'), result)
        check_verification_summary(result.stdout, success=esp == root == 'match', include_esp=True,
                                   profile=profile or 'cli')
        require('Verification passed:' not in result.stderr, result)
        require([line for line in result.stdout.splitlines() if 'File comparison profile:' in line] ==
                [f'File comparison profile: {profile or "cli"}'], result)
        require(before == (sparse_digest(image), shell.read_bytes()) and not (work / 'mountdir').exists(), result)
        for part, status in [('ESP', esp), ('Ext2', root)]:
            label = {config: 'mismatch', 'cleanup': 'error', 'skip': 'not run',
                     'missing-marker': 'mismatch', 'invalid-marker': 'mismatch'}.get(status, status)
            require(f'/dev/sda: {part}: {label}' in result.stdout.splitlines(), result)
        hints = [line for line in (result.stdout + '\n' + result.stderr).splitlines() if 'Recovery:' in line]
        expected = []
        if area:
            expected = [f'Recovery: Back up your data. Use the original installation ISO to check the {area}.']
        elif esp == root == 'match':
            expected = ['Recovery: Try a UEFI boot without the ISO. Bootability is not guaranteed.']
        require(hints == expected, result)
        if esp == config:
            require(f'ESP: file content mismatch: {config}' in result.stderr, result)
        if reason:
            require(reason in result.stderr, result)

    mounted = work / 'block/root/mounted'
    mounted.write_text('1\n')
    check('skip', 'skip', 'mounted partition')
    check('skip', 'skip', 'mounted partition', profile='desktop')
    mounted.write_text('0\n')
    check('match', 'match', profile='cli')
    with image.open('r+b', buffering=0) as disk:
        byte = os.pread(disk.fileno(), 1, offset)
        for esp in ('match', config):
            if esp == config:
                os.pwrite(disk.fileno(), bytes([byte[0] ^ 1]), offset)
            check(esp, 'match', area='ESP metadata and boot files' if esp == config else None)
            shell.write_bytes(b'!' + good[1:])
            check(esp, 'mismatch', 'content verification failed',
                  area='metadata and files on both ESP and Ext2' if esp == config else 'Ext2 metadata and files')
            shell.write_bytes(good)
            marker = etc / 'szpontinstall.commit'
            marker.rename(work / 'saved-marker')
            area = ('ESP and ' if esp == config else '') + 'uncommitted Ext2 installation'
            check(esp, 'missing-marker', area=area)
            require(not marker.exists(), marker)
            marker.write_text('invalid\n')
            check(esp, 'invalid-marker', area=area)
            require(marker.read_text() == 'invalid\n', marker)
            (work / 'saved-marker').replace(marker)
        check(config, 'error', 'cannot safely read Ext2')
        check(config, 'cleanup', 'private mountpoint cleanup failed')
        os.pwrite(disk.fileno(), byte, offset)
    check('error', 'match', 'cannot open disk for reading')


def verify_esp_cli(work, image, guid, offsets):
    block = work / 'block'
    for name in ('esp', 'root'):
        (work / name).rename(block / name)
    (block / 'sda/partition_table').write_text('gpt\n')

    def check(error=None, *, device='/dev/sda', opened=True, source=image, expected=None):
        if expected is None:
            expected = 'match' if not error else 'skip' if not opened else 'error'
        env = dict(os.environ, TEST_ESP_IMAGE=str(source), TEST_INSPECT_ERROR='1', TEST_ESP_RESULT=expected)
        if not opened:
            env['TEST_NO_OPEN'] = '1'
        before = sparse_digest(image)
        result = subprocess.run([work / 'deploy-regression', '--verify-esp', '--disk', device],
                                cwd=work, env=env, text=True, capture_output=True, timeout=10)
        require(sparse_digest(image) == before, 'CLI verification changed disk')
        require(not os.path.lexists(work / 'mountdir'), 'ESP verification created mountpoint')
        require(result.returncode == int(bool(error)) and 'GPT written' not in result.stderr and
                (error in result.stderr if error else
                 f'all four boot files match the current ISO and root PARTUUID={guid}' in result.stdout), result)

    check()
    for name in ('sda', 'esp', 'root'):
        (block / name / 'ro').write_text('1\n')
    check()
    verify_all_cli(work, image, guid, offsets[-1][0])
    check('select a whole disk', device='/dev/esp', opened=False)
    for attr, value, reason in [('esp/start', '4096', 'no matching SzpontOS GPT layout'),
                                ('esp/partuuid', str(guid), 'ambiguous root PARTUUID'),
                                ('sda/partition_table', 'stale', 'stale partition table'),
                                ('root/mounted', '1', 'mounted partition'),
                                ('esp/ro', '0', 'inconsistent partition metadata'),
                                ('sda/mounted', '1', 'disk or child partition is mounted')]:
        path = block / attr
        saved = path.read_bytes()
        path.write_text(value + '\n')
        check(reason, opened=False)
        path.write_bytes(saved)
    root_id = block / 'root/partuuid'
    root_id.write_text(f'{uuid.UUID(int=2)}\n')
    check('file content mismatch: boot/limine/limine.conf', expected='boot/limine/limine.conf')
    root_id.write_text(f'{guid}\n')
    asset = work / 'live/szpontinstall/initramfs.tar'
    asset.rename(work / 'saved-initramfs')
    check('cannot verify boot resources from the current ISO', opened=False, expected='error')
    (work / 'saved-initramfs').rename(asset)
    check('verification read failed', source='/dev/null')
    check('cannot open disk for reading', source='missing-image')
    with image.open('r+b', buffering=0) as disk:
        for offset, reason in [(MIB + 36, 'FAT32 metadata mismatch'), *offsets]:
            original = os.pread(disk.fileno(), 1, offset)
            os.pwrite(disk.fileno(), bytes([original[0] ^ 1]), offset)
            check(reason, expected=reason.partition(': ')[2] or 'metadata')
            os.pwrite(disk.fileno(), original, offset)
    for name in ('esp', 'root'):
        (block / name).rename(work / name)
    (block / 'sda/partition_table').write_text('unrecognized\n')
    (block / 'sda/ro').write_text('0\n')


def install_host(work, parser, sector):
    total = 8706 * MIB // sector
    block = work / 'block'
    (block / 'sda/queue/logical_block_size').write_text(f'{sector}\n')
    for name, number, start, length in [('esp', 1, 1, 512), ('root', 2, 513, 8192)]:
        (work / name / 'queue').mkdir(parents=True)
        attrs = {'parent': 'sda', 'partition': number, 'start': start * 2048, 'size': length * 2048,
                 'mounted': 0, 'ro': 0, 'queue/logical_block_size': sector}
        for key, value in attrs.items():
            (work / name / key).write_text(f'{value}\n')
    image = work / 'install.img'
    with image.open('w+b', buffering=0) as disk:
        disk.truncate(total * sector)
        ends = (0, total * sector - MIB)
        for offset in ends:
            disk.seek(offset)
            disk.write(b'\xa5' * MIB)
        before = [digest(image, offset, MIB) for offset in ends]
        for mode in ('deploy', 'install'):
            for fault in ('blocks', 'inodes', 'inventory'):
                case = f'{mode}-{fault}'
                result = subprocess.run([parser, 'installer', case, str(sector), str(total)], cwd=work,
                                        stdin=disk, capture_output=True, text=True, timeout=15)
                reason = ('cannot revalidate existing partition nodes' if fault == 'inventory' else
                          'insufficient Ext2 capacity: required')
                require(result.returncode == 0 and reason in result.stderr
                        and (fault == 'inventory' or 'available' in result.stderr) and 'disk was not modified' in result.stderr
                        and 'GPT: writing' not in result.stdout, f'{case}: {result.stderr} {result.stdout}')
                require(before == [digest(image, offset, MIB) for offset in ends], f'{case}: GPT regions changed')
                require(not os.path.lexists(work / 'mountdir'), f'{case}: leaked mountpoint')
    (block / 'sda').rename(block / 'sdb')
    result = subprocess.run([parser, 'installer', 'wizard-write-gpt', str(sector), str(total)], cwd=work,
                            input='1\n1\n/dev/sdb\n', capture_output=True, text=True, timeout=15)
    (block / 'sdb').rename(block / 'sda')
    require(result.returncode == 0 and 'failed at GPT: writing partition table: backup GPT table write failed' in result.stderr
            and 'Disk writes started' in result.stderr and 'Installation complete.' not in result.stdout
            and result.stderr.count('Recovery (profile: cli)') == 1 and 'desktop' not in result.stderr
            and [line.strip() for line in result.stderr.splitlines() if 'szpontinstall --' in line] == [
                'szpontinstall --inspect --disk /dev/sdb', 'szpontinstall --verify-all --disk /dev/sdb --profile cli']
            and ('Cleanup failed;' in result.stderr) == (sector == 4096), result)
    if sector == 4096:
        (work / 'mountdir/busy').rmdir()
        (work / 'mountdir').rmdir()
    for case, error in [('engine-install-reserve', None), ('engine-install-write-gpt', None),
                        ('engine-install-deploy', None), ('engine-install', None),
                        ('install-reserve', 'cannot reserve whole disk'), ('install-write-gpt', 'partial GPT write'),
                        ('install-write-fat', 'FAT32: metadata write failed'), ('install-write-ext', 'Ext2: metadata write failed'),
                        ('install-esp', 'ESP: verification read failed'), ('install-rescan', 'rescan failed'),
                        ('install-publish', 'Cannot rediscover partitions in SysFS'),
                        ('install-resolve', 'cannot rediscover deployment target'),
                        ('install-orphan', 'cannot establish partition identity'),
                        ('install-deploy', 'deployment incomplete'), ('install', None)]:
        with image.open('w+b', buffering=0) as disk:
            disk.truncate(total * sector)
            result = subprocess.run([parser, 'installer', case, str(sector), str(total)], cwd=work,
                                    stdin=disk, capture_output=True, text=True, timeout=120)
            require(result.returncode == 0 and ('Installation complete.' in result.stdout) == (case == 'install'),
                    f'{case}: {result.stderr} {result.stdout}')
            require(not os.path.lexists(work / 'mountdir'), f'{case}: leaked mountpoint')
            if case in ('install-publish', 'install-resolve', 'install-orphan'):
                require('Deploying' not in result.stdout and 'GPT: writing' in result.stdout, result)
            if error:
                summary = ('disk was not modified' if case == 'install-reserve' else
                           'installation incomplete; disk may have been modified')
                require(error in result.stderr and summary in result.stderr, result.stderr)
            if (block / 'root').exists():
                for name in ('esp', 'root'):
                    (block / name).rename(work / name)
                (block / 'sda/partition_table').write_text('unrecognized\n')
            disk.seek(2 * sector + 128 + 16)
            guid = uuid.UUID(bytes_le=disk.read(16))
    entry = ('    protocol: limine\n    resolution: 1280x800x32\n    kernel_path: boot():/boot/szpontos-kernel\n'
             '    module_path: boot():/boot/initramfs.tar\n')
    options = f'root=PARTUUID={guid} rootfstype=ext2 rw szpontinstall.require_commit'
    config = (f'timeout: 3\nserial: yes\n\n/SzpontOS\n{entry}    cmdline: {options}\n'
              f'\n/SzpontOS rescue\n{entry}    cmdline: rescue {options}\n'
              f'\n/SzpontOS text login\n{entry}    cmdline: {options} szpontinstall.text\n')
    offsets = []
    with image.open('rb') as disk:
        disk.seek(MIB)
        esp = disk.read(4 * MIB)  # Includes all four small fixture files.
    for path in ('EFI/BOOT/BOOTX64.EFI', 'boot/szpontos-kernel', 'boot/initramfs.tar', 'boot/limine/limine.conf'):
        expected = config.encode() if path.endswith('.conf') else (work / 'live/szpontinstall' / Path(path).name).read_bytes()
        actual = subprocess.check_output(['mcopy', '-i', f'{image}@@{MIB}', '::/' + path, '-'])
        require(actual == expected, f'installed ESP mismatch: {path}')
        offsets.append((MIB + esp.index(actual), f'file content mismatch: {path}'))
    verify_esp_cli(work, image, guid, offsets)
    for name in ('esp', 'root'):
        shutil.rmtree(work / name)
    image.unlink()
    print(f'PASS --install ({sector} B): UEFI files, root PARTUUID, rescue, failure ordering', flush=True)


def framework_includes(root):
    return [arg for name in ('install', 'accounts', 'session')
            for arg in ('-I', root / f'userland/lib/libszpont{name}/include')]


def installer_support(root):
    core = root / 'userland/lib/libszpontinstall/src'
    accounts = root / 'userland/lib/libszpontaccounts'
    argon = root / 'third_party/argon2'
    return [*(core / f'install_{name}.c' for name in ('config', 'repair', 'reinstall', 'fresh', 'recovery')),
            accounts / 'account_store.c', accounts / 'install_accounts.c', root / 'libc/src/stdlib/crypt.c',
            '-DARGON2_NO_THREADS', '-I', argon / 'include', '-I', argon / 'src',
            *(argon / 'src' / f'{name}.c' for name in ('argon2', 'core', 'encoding', 'ref', 'blake2/blake2b'))]


def installer_compilers(root):
    cc = shlex.split(os.environ.get('CC', 'cc')) + ['-std=c17', '-O1', '-g', '-D_DEFAULT_SOURCE',
                                                   *framework_includes(root), '-include', root / 'libc/include/crypt.h',
                                                   '-idirafter', root / 'kernel/include/uapi']
    cli_cc = cc + ['-Dmain=installer_main', '-Dopen=test_open', '-Dgeteuid=test_geteuid',
                   '-Dioctl=test_ioctl', '-DBLOCK_ROOT="block"']
    return cc, cli_cc


def compile_installer_host(folder):
    root = Path(__file__).resolve().parents[1]
    cc, cli_cc = installer_compilers(root)
    cli = [folder / 'szpontinstall.o', folder / 'deploy_engine.o']
    subprocess.run(cli_cc + ['-c', root / 'userland/szpontinstall/szpontinstall.c', '-o', cli[0]], check=True)
    subprocess.run(cli_cc + ['-Dinstall_ext2_uuid=test_ext2_uuid', '-Dgetentropy=test_entropy',
                             '-Dscandir=test_scandir', '-c', root / 'userland/lib/libszpontinstall/src/install_engine.c',
                             '-o', cli[1]], check=True)
    binary = folder / 'deploy-host/deploy-regression'
    binary.parent.mkdir(exist_ok=True)
    sources = [root / 'userland/lib/libszpontinstall/src' / f'install_{name}.c'
               for name in ('gpt', 'gpt_io', 'io', 'fat32', 'ext2', 'boot', 'progress', 'preview')]
    sources += [root / 'userland/szpontinstall' / f'install_{name}.c' for name in ('interactive', 'gui_controller')]
    subprocess.run(cc + ['-I', root, '-DLIVE_ROOT="live"', '-DINSTALL_GUI_LOG="gui.log"',
                         root / 'scripts/tests/deploy_regression.c', *cli, *sources, *installer_support(root), '-o', binary], check=True)
    return binary


def compile_host(folder):
    root = Path(__file__).resolve().parents[1]
    binary = folder / "partition-regression"
    cli = [folder / 'szpontinstall.o', folder / 'install_engine.o']
    ext = folder / 'install_ext2.o'
    fat = folder / 'install_fat32.o'
    cc, cli_cc = installer_compilers(root)
    installer = compile_installer_host(folder)
    subprocess.run(cli_cc + ['-c', root / 'userland/lib/libszpontinstall/src/install_engine.c', '-o', cli[1]], check=True)
    deployment_host(folder, installer)
    deploy = folder / 'install_deploy.o'
    subprocess.run(cc + ['-DLIVE_ROOT="live"', '-DTARGET="mountdir"', '-Dinstall_deploy=unused_deploy', '-c',
                         root / 'userland/lib/libszpontinstall/src/install_deploy.c', '-o', deploy], check=True)
    subprocess.run(cc + ['-Dinstall_ext2_geometry=real_ext2_geometry',
                         '-Dgetentropy=test_ext_entropy', '-Dmalloc=test_ext_malloc',
                         '-Dfree=test_ext_free', '-c', root / 'userland/lib/libszpontinstall/src/install_ext2.c',
                         '-o', ext], check=True)
    subprocess.run(cc + ['-Dcalloc=test_fat_calloc', '-Dfree=test_fat_free', '-Dpread=test_pread', '-c',
                         root / 'userland/lib/libszpontinstall/src/install_fat32.c', '-o', fat], check=True)
    io = folder / 'install_io.o'
    subprocess.run(shlex.split(os.environ.get('CC', 'cc')) + ['-std=c17', '-O1', '-g',
                   '-Dpread=test_pread', '-Dpwrite=test_pwrite', '-Dfsync=test_fsync',
                   '-Dfstat=test_fstat', '-Dioctl=test_ioctl', *framework_includes(root), '-idirafter', root / 'kernel/include/uapi',
                    '-c', root / 'userland/lib/libszpontinstall/src/install_io.c', '-o', io], check=True)
    interactive = folder / 'install_interactive.o'
    subprocess.run(cc + ['-D_DEFAULT_SOURCE', '-c', root / 'userland/szpontinstall/install_interactive.c',
                         '-o', interactive], check=True)
    gc = "-Wl,-dead_strip" if platform.system() == "Darwin" else "-Wl,--gc-sections"
    host_cc = shlex.split(os.environ.get('CC', 'cc')) + [
        '-std=c17', '-O1', '-g', '-ffunction-sections', '-fdata-sections', '-fno-builtin', gc,
        '-idirafter', root / 'kernel/include', '-I', root, *framework_includes(root)]
    gui = folder / 'install-gui-regression'
    subprocess.run(cc + ['-ffunction-sections', '-fdata-sections', '-fno-builtin', gc, '-I', root,
                   root / 'scripts/tests/install_gui_regression.c', *installer_support(root),
                   root / 'userland/lib/libszpontinstall/src/install_deploy.c',
                   root / 'userland/lib/libszpontinstall/src/install_progress.c',
                   root / 'userland/lib/libszpontinstall/src/install_preview.c', '-o', gui], check=True)
    subprocess.run([gui.resolve()], cwd=folder, check=True, timeout=15)
    for fs in ('devfs', 'sysfs', 'runtime_partitions', 'boot_options', 'root_device'):
        regression = folder / f'{fs}-regression'
        # DevFS pins managed nodes through the real VFS lookup helpers.
        support = [root / 'kernel/src/fs/vfs.c'] if fs in ('devfs', 'runtime_partitions') else []
        if fs == 'devfs':
            support.append('-Dkmalloc=kzalloc')
        subprocess.run(host_cc + [root / f'scripts/tests/{fs}_regression.c', *support, '-pthread', '-o', regression], check=True)
        subprocess.run([regression.resolve()], cwd=folder if fs == 'root_device' else None, check=True, timeout=15)
    subprocess.run(host_cc + ['-D_DEFAULT_SOURCE', '-idirafter', root / 'kernel/include/uapi',
                   root / 'scripts/tests/partition_regression.c',
                   root / 'userland/lib/libszpontinstall/src/install_gpt.c', root / 'userland/lib/libszpontinstall/src/install_gpt_io.c',
                   fat, ext, *cli, deploy, '-DLIVE_ROOT="live"', root / 'userland/lib/libszpontinstall/src/install_boot.c',
                   interactive, root / 'userland/lib/libszpontinstall/src/install_progress.c',
                   root / 'userland/lib/libszpontinstall/src/install_preview.c',
                   io, '-include', root / 'libc/include/crypt.h', *installer_support(root), '-pthread', '-o', str(binary)], check=True)
    for sector in (512, 4096):
        install_host(folder / 'deploy-host', binary, sector)
    return binary


def host_check(binary, iso, name, image, sector, count, partuuid, status, readonly=False, fault="none"):
    result = subprocess.run([binary, image, str(sector), str(count), partuuid, "readonly" if readonly else "rw",
                             status, fault],
                            text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=15)
    if iso is not None:
        (iso.parent / f"partitions-host-{name}.log").write_text(result.stdout)
    require(result.returncode == 0 and "PARTITION_HOST_PASS" in result.stdout,
            f"host regression {name} (exit {result.returncode}):\n{result.stdout}")
    if fault in ('alloc:5', 'alloc:6', 'alloc:7', 'register'):
        require(result.stdout.count('cannot publish partitions on disk0:') == 1, result.stdout)


def check_plan(text, sector, total):
    ranges = [(int(a), int(b)) for a, b in re.findall(r'\[(\d+),(\d+)\)', text)]
    backup = {512: 33, 4096: 5}[sector]
    require(len(ranges) == 6 and ranges[0] == (0, backup + 1)
            and ranges[-1] == (total - backup, total), text)
    require(all(a <= b for a, b in ranges) and all(left[1] == right[0]
            for left, right in zip(ranges, ranges[1:])), text)
    esp, root = ranges[2:4]
    require(all(lba * sector % MIB == 0 for lba in (*esp, *root)), text)
    require(tuple(lba * sector // MIB for lba in (*esp, *root)) == (1, 513, 513, 8705), text)
    require('ESP FAT32 (EF00)' in text and 'Linux Ext2 (8300)' in text
            and '512 MiB' in text and '8192 MiB' in text, text)
    free = total - backup - root[1]
    require(f'{free} sectors ({free * sector} B)' in text, text)
    return esp, root


def generated_ext2(parser, folder):
    block = 4096
    # Default plan, partial sparse group, and a two-block descriptor table.
    for blocks in (2097152, 40960, 129 * 32768):
        size = blocks * block
        data = subprocess.check_output([parser, 'ext2', '512', str(size)])
        require(data == subprocess.check_output([parser, 'ext2', '4096', str(size)]),
                'sector-dependent Ext2 metadata')
        image = folder / 'reference.ext2'
        with image.open('wb') as disk:
            disk.truncate(size)
        subprocess.run([executable('mke2fs'), '-q', '-t', 'ext2', '-r', '1', '-b', '4096', '-g', '32768',
                        '-I', '256', '-i', '16384', '-m', '5', '-E', 'nodiscard,lazy_itable_init=1',
                        '-O', 'none,filetype,sparse_super,large_file', image], check=True)
        dump = subprocess.check_output([executable('dumpe2fs'), '-g', image], text=True, env=dict(os.environ, LC_ALL='C'))
        rows = [line.split(':') for line in dump.splitlines() if line[:1].isdigit()]
        with image.open('rb') as disk:
            disk.seek(1024)
            reference = disk.read(1024)
            disk.seek(block)
            descriptors = disk.read(32 * len(rows))
        image.unlink()
        sb = data[1024:2048]
        for start, end in ((0, 12), (20, 44), (56, 60), (76, 80), (84, 104)):
            require(sb[start:end] == reference[start:end], f'Ext2 superblock offset {start}')
        require(struct.unpack_from('<III', sb, 92) == (0, 2, 3), 'Ext2 feature masks')
        require(len(rows) == (blocks + 32767) // 32768, 'Ext2 group count')
        ipg = struct.unpack_from('<I', sb, 40)[0]
        table_blocks = (len(rows) + 127) // 128
        table = data[block:(1 + table_blocks) * block]
        offset = free_blocks = free_inodes = 0
        for i, row in enumerate(rows):
            number, first, superblock, gdt, bb, ib, it = row
            first, bb, ib, it = map(int, (first, bb, ib, it))
            require(int(number) == i and first == i * 32768, 'Ext2 group start')
            prefix = data[offset:offset + (it - first) * block]
            offset += len(prefix)
            if int(superblock) != -1:
                require(int(superblock) == first and gdt == f'{first + 1}-{first + table_blocks}',
                        'Ext2 sparse descriptor range')
                pos = 0 if i else 1024
                copy = prefix[pos:pos + 1024]
                require(copy == sb[:90] + struct.pack('<H', i) + sb[92:] and
                        prefix[block:-2 * block] == table, f'Ext2 super/GDT copy {i}')
            else:
                require(gdt == '-1' and bb == first, 'unexpected sparse copy')
            entry = table[i * 32:(i + 1) * 32]
            require(entry[:12] == descriptors[i * 32:i * 32 + 12] and
                    struct.unpack_from('<III', entry) == (bb, ib, it), f'Ext2 descriptor {i}')
            count = min(32768, blocks - first)
            used = it - first + ipg // 16 + (i == 0)
            reserved = 0 if i else 10
            require(ib == bb + 1 and it == ib + 1 and used <= count, 'Ext2 metadata overlap')
            # Unlike mke2fs, the installer reserves only /, not lost+found.
            require(struct.unpack_from('<HHH', entry, 12) == (count - used, ipg - reserved, int(i == 0)),
                    'Ext2 group counters')
            for bitmap, total, busy in ((prefix[-2 * block:-block], count, used),
                                        (prefix[-block:], ipg, reserved)):
                free_mask = ((1 << (total - busy)) - 1) << busy
                require(int.from_bytes(bitmap, 'little') ^ free_mask == (1 << 32768) - 1,
                        f'Ext2 bitmap {i}')
            free_blocks += count - used
            free_inodes += ipg - reserved
        require(offset == len(data) and struct.unpack_from('<II', sb, 12) == (free_blocks, free_inodes),
                'Ext2 superblock counters or prefix length')


def formatted_ext2(parser, image, sector, total):
    start, size = 513 * MIB, 8192 * MIB
    root = image.with_name('root.ext2')

    def outside():
        return (digest(image, 0, start), digest(image, start + size, total * sector - start - size))

    before = outside()
    # Compare every prefix with the generator checked against mke2fs above.
    expected = bytearray(subprocess.check_output([parser, 'ext2', str(sector), str(size)]))
    with image.open('r+b', buffering=0) as disk, root.open('wb') as out:
        for i in range(64):
            disk.seek(start + i * 128 * MIB + 2 * MIB)
            disk.write(b'\xa5' * 4096)
        subprocess.run([parser, 'format-root', str(sector), str(total)], stdin=disk, check=True, timeout=120)
        require(image.stat().st_size == total * sector and before == outside(), 'Ext2 damaged GPT or ESP')
        offset = 0
        # Only the group metadata and / have backing data in this sparse fixture.
        out.truncate(size)
        for i in range(64):
            table, = struct.unpack_from('<I', expected, 4096 + i * 32 + 8)
            length = (table - i * 32768) * 4096
            disk.seek(start + i * 128 * MIB)
            prefix = disk.read(length)
            if i == 0:
                fsid = prefix[1128:1144]
                require(uuid.UUID(bytes=fsid).version == 4, 'Ext2 UUID')
            if length > 8192:
                at = offset + (104 if i else 1128)
                expected[at:at + 16] = fsid
            require(prefix == expected[offset:offset + length], f'Ext2 metadata group {i}')
            offset += length
            inodes = disk.read(2 * MIB)
            empty = inodes if i else inodes[:256] + inodes[512:]
            require(len(inodes) == 2 * MIB and empty == bytes(len(empty)), f'Ext2 inode table {i}')
            out.seek(i * 128 * MIB)
            out.write(prefix)
            out.write(inodes)
            if not i:
                out.write(disk.read(4096))
    subprocess.run([executable('e2fsck'), '-fn', root], check=True)

    def debug(command):
        return subprocess.check_output([executable('debugfs'), '-R', command, root], text=True, env=dict(os.environ, LC_ALL='C'))

    stat = debug('stat /')
    require(re.search(r'Inode: 2\s+Type: directory\s+Mode:\s+0755', stat) and
            re.search(r'Size:\s+4096\b', stat) and re.search(r'Links: 2\s+Blockcount: 8\b', stat), stat)
    entries = debug('ls -p /')
    require(re.findall(r'^/2/0?40755/0/0/([^/]+)/', entries, re.M) == ['.', '..'], entries)
    root.unlink()


def sparse_digest(image):
    # Include the size and every backed extent, without hashing GiB of holes.
    size = image.stat().st_size
    result = hashlib.sha256(struct.pack('<Q', size))
    with image.open('rb', buffering=0) as disk:
        end = 0
        while end < size:
            try:
                start = disk.seek(end, os.SEEK_DATA)
                end = disk.seek(start, os.SEEK_HOLE)
            except OSError as exc:
                if exc.errno == errno.ENXIO:
                    break
                if exc.errno == errno.EINVAL:
                    return digest(image, 0, size)
                raise
            result.update(struct.pack('<QQ', start, end))
            result.update(bytes.fromhex(digest(image, start, end - start)))
    return result.hexdigest()


def verify_fat32(parser, image, sector, total, root, fat_bytes, cluster):
    def verify(expected, eof=-1):
        before = sparse_digest(image)
        with image.open('rb') as disk:
            subprocess.run([parser, 'verify-esp', str(sector), str(total), expected, str(eof)],
                           stdin=disk, check=True, timeout=15)
        require(sparse_digest(image) == before, f'ESP verification modified image: {expected}')

    verify('ok')
    verify('source')
    for eof in (MIB + sector - 1, root + 17, root + 25 * cluster + 100):
        verify('read', eof)
    backup = MIB + 6 * sector
    faults = [(at, 'metadata') for at in (MIB + 36, backup + 67, backup + 50,
                                          root - 2 * fat_bytes + 28, root - fat_bytes + 28,
                                          root + 2 * cluster + 64 + 26)]
    faults += [(root + 6 * cluster, 'EFI/BOOT/BOOTX64.EFI'),
               (root + 7 * cluster + 65534, 'boot/szpontos-kernel'),
               (root + 23 * cluster + 8191, 'boot/initramfs.tar'),
               (root + 25 * cluster + 196, 'boot/limine/limine.conf')]
    with image.open('r+b', buffering=0) as disk:
        for at, expected in faults:
            disk.seek(at)
            original = disk.read(1)
            disk.seek(at)
            disk.write(bytes([original[0] ^ 1]))
            verify(expected)
            disk.seek(at)
            disk.write(original)
        for base in (MIB, backup):
            disk.seek(base + 67)
            disk.write(struct.pack('<I', 0xfedcba98))
        verify('ok')
        for base in (MIB, backup):
            disk.seek(base + 67)
            disk.write(struct.pack('<I', 43))
    print(f'PASS ESP {sector}: read-only verification, serials, metadata and per-file faults', flush=True)


def generated_fat32(parser, image, sector, total):
    esp = image.with_name('esp.img')
    with image.open('r+b', buffering=0) as disk:
        def read(at, length):
            disk.seek(at)
            return disk.read(length)

        end = 513 * MIB
        prefix = read(0, MIB)
        suffix = read(end, sector)
        backup = read(total * sector - MIB, MIB)
        disk.seek(MIB)
        disk.write(b'\xa5' * (2 * MIB))
        subprocess.run([parser, 'fat32', str(sector), str(total)], stdin=disk, check=True, timeout=15)
        require(image.stat().st_size == total * sector and read(0, MIB) == prefix and
                read(end, sector) == suffix and read(total * sector - MIB, MIB) == backup,
                'ESP format damaged GPT or Ext2')
        boot = read(MIB, sector)
        require(struct.unpack_from('<H', boot, 11)[0] == sector and boot[16] == 2 and
                struct.unpack_from('<II', boot, 28) == (MIB // sector, 512 * MIB // sector) and
                struct.unpack_from('<IHH', boot, 44) == (2, 1, 6) and
                struct.unpack_from('<I', boot, 67)[0] == 43, 'ESP BPB')
        require(read(MIB, 3 * sector) == read(MIB + 6 * sector, 3 * sector), 'ESP backup')
        reserved, = struct.unpack_from('<H', boot, 14)
        fat, = struct.unpack_from('<I', boot, 36)
        root = MIB + (reserved + 2 * fat) * sector
        cluster = boot[13] * sector
        count = (end - root) // cluster
        require(count >= 65525 and count + 2 <= fat * sector // 4 and
                struct.unpack('<II', read(MIB + sector + 488, 8)) == (count - 1, 3), 'ESP FSInfo')
        table = struct.pack('<III', 0xffffff8, 0xfffffff, 0xfffffff).ljust(fat * sector, b'\0')
        require(read(MIB + reserved * sector, 2 * len(table)) == table * 2 and
                read(root, cluster) == bytes(cluster) and read(root + cluster, sector) == b'\xa5' * sector,
                'ESP FAT copies, root or free cluster')
        # Only the first two MiB of this sparse partition have backing data.
        with esp.open('wb') as out:
            out.write(read(MIB, 2 * MIB))
            out.truncate(end - MIB)

    subprocess.run([executable('fsck.fat'), '-n', esp], check=True)
    subprocess.run(['mdir', '-i', esp, '::/'], check=True)
    sample = image.with_name('sample.bin')
    sample.write_bytes(bytes(range(256)) * 65)
    subprocess.run(['mcopy', '-i', esp, sample, '::/TEST.BIN'], check=True)
    sample.unlink()
    subprocess.run(['mcopy', '-i', esp, '::/TEST.BIN', sample], check=True)
    require(sample.read_bytes() == bytes(range(256)) * 65, 'ESP mtools round trip')
    subprocess.run([executable('fsck.fat'), '-n', esp], check=True)

    with image.open('r+b', buffering=0) as disk:
        subprocess.run([parser, 'populate', str(sector), str(total)], stdin=disk, check=True, timeout=15)
        require(read(0, MIB) == prefix and read(end, sector) == suffix and
                read(total * sector - MIB, MIB) == backup, 'ESP population damaged GPT or Ext2')
        require(read(MIB, 3 * sector) == read(MIB + 6 * sector, 3 * sector) and
                struct.unpack('<II', read(MIB + sector + 488, 8)) == (count - 26, 28), 'populated FSInfo')
        first = read(MIB + reserved * sector, fat * sector)
        require(first == read(root - len(first), len(first)) and not any(first[28 * 4:]), 'populated FAT copies')
        with esp.open('wb') as out:
            out.write(read(MIB, 2 * MIB))
            out.truncate(end - MIB)

    subprocess.run([executable('fsck.fat'), '-n', esp], check=True)
    files = {'boot/limine/limine.conf': (1, 197), 'boot/initramfs.tar': (2, 8192),
             'EFI/BOOT/BOOTX64.EFI': (3, 4097), 'boot/szpontos-kernel': (4, 65535)}
    listing = subprocess.check_output(['mdir', '-b', '-s', '-i', esp, '::/'], text=True)
    require(set(listing.splitlines()) == {'::/' + path for path in files} |
            {'::/EFI/', '::/EFI/BOOT/', '::/boot/', '::/boot/limine/'}, listing)
    for path, (seed, size) in files.items():
        subprocess.run(['mcopy', '-o', '-i', esp, '::/' + path, sample], check=True)
        require(sample.read_bytes() == bytes((seed + i + i // 4096) % 256 for i in range(size)), path)
    verify_fat32(parser, image, sector, total, root, len(first), cluster)
    print(f'PASS ESP {sector}: mirrored FAT, boot paths, file contents and I/O faults', flush=True)


def generated_gpt(parser, iso, folder, sector, total, ranges):
    last = total - 1
    first_usable = 2 + 16384 // sector
    backup = last - 16384 // sector
    split = first_usable * sector
    image = folder / 'generated.img'

    def write_image():
        markers = [split, MIB, 513 * MIB, backup * sector - sector]
        with image.open('w+b', buffering=0) as disk:
            disk.truncate(total * sector)
            for index, pos in enumerate(markers, 1):
                disk.seek(pos)
                disk.write(bytes([index]) * sector)
            expected = subprocess.check_output([parser, 'write', str(sector), str(total)], stdin=disk, timeout=15)
            require(image.stat().st_size == total * sector, 'GPT changed image size')
            for index, pos in enumerate(markers, 1):
                disk.seek(pos)
                require(disk.read(sector) == bytes([index]) * sector, f'GPT overwrote data at {pos}')
            disk.seek(0)
            primary = disk.read(split)
            disk.seek(backup * sector)
            actual = primary + disk.read()
            require(actual == expected, 'on-disk GPT differs from generator')
            return actual

    if total * sector > (1 << 63) - 1:
        raw = subprocess.check_output([parser, 'generate', str(sector), str(total)], timeout=5)
    else:
        raw = write_image()
    entries = validate_gpt(raw, sector, total, ranges)
    if total * sector > (1 << 63) - 1:
        return
    if ranges[1][1] == backup:  # Minimum disk, no gap after Ext2.
        generated_fat32(parser, image, sector, total)
        formatted_ext2(parser, image, sector, total)
    for change, status in [('valid', 'gpt'), ('primary-table', 'gpt-degraded'),
                           ('backup-crc', 'gpt-degraded'), ('both-crc', 'rejected')]:
        if change != 'valid':
            write_image()
            change_gpt(image, sector, change)
        host_check(parser, iso, f'generated-{sector}-{total}-{change}', image, sector,
                   0 if status == 'rejected' else 2, entries[1][2], status, True, f'installer:{entries[0][2]}')


def check_sysfs(guest, device, attrs):
    for key, expected in attrs.items():
        text = guest.command(f'cat /sys/class/block/{device}/{key}')
        require(str(expected) in text.splitlines(), f'{device}/{key}: expected {expected}\n{text}')


def check_installed_gpt(guest, size, entries):
    check_sysfs(guest, 'sda', {'partition_table': 'gpt', 'size': size // 512,
                               'queue/logical_block_size': 512, 'mounted': 0})
    sizes = {'sda': size}
    for number, (first, end, ident) in enumerate(entries, 1):
        device = f'sda{number}'
        sizes[device] = (end - first) * 512
        check_sysfs(guest, device, {'parent': 'sda', 'partition': number, 'start': first,
                                     'size': end - first, 'partuuid': ident, 'ro': 0,
                                     'queue/logical_block_size': 512})
    # The old MBR also had sda1 and sda2, plus sda3 and sda4.
    sysfs = guest.command('ls /sys/class/block')
    require(sorted(re.findall(r'\bsda\d*\b', sysfs)) == sorted(sizes), sysfs)
    devfs = guest.command('ls -l /dev')
    nodes = [(dev, int(length)) for length, dev in re.findall(r'(?m) (\d+) (sda\d*)$', devfs)]
    require(sorted(nodes) == sorted(sizes.items()), devfs)


def check_filesystem(image, entry, suffix, command):
    first, end, _ = entry
    start, stop = first * 512, end * 512
    require(start % MIB == stop % MIB == 0, 'unaligned partition')
    part = image.with_suffix(suffix)
    subprocess.run(['dd', f'if={image}', f'of={part}', 'bs=1M', f'skip={start // MIB}',
                    f'count={(stop - start) // MIB}', 'conv=sparse', 'status=none'], check=True)
    require(part.stat().st_size == stop - start, 'short partition extraction')
    subprocess.run([*command, part], check=True)
    part.unlink()


def reserved_ext2(iso, image, entries):
    size = image.stat().st_size
    first, end, _ = entries[1]
    start, stop = first * 512, end * 512

    def outside():
        return image.stat().st_size, digest(image, 0, start), digest(image, stop, size - stop)

    with image.open('r+b') as disk:
        disk.seek(start)
        disk.write(b'SZPONT-EXT2-SCRATCH\0')
    before = outside()
    with Guest(iso, 'reserved-ext2', [image], 512) as guest:
        check_installed_gpt(guest, size, entries)
        text = guest.command('blockcheck write-ext2', timeout=180)
        require('EXT2_WRITE_PASS' in text, text)
    require(outside() == before, 'format changed bytes outside Ext2')
    with Guest(iso, 'reserved-ext2-reboot', [image], 512) as guest:
        check_installed_gpt(guest, size, entries)
        guest.command('mount -t ext2 -o rw /dev/sda2 /mnt')
        require('/dev/sda2 on /mnt type ext2 (rw)' in guest.command('mount'), 'Ext2 not mounted rw')
        guest.command('echo ext2-roundtrip > /mnt/probe')
        require('ext2-roundtrip' in guest.command('cat /mnt/probe').splitlines(), 'Ext2 readback')
        guest.command('rm /mnt/probe')
        guest.command('cat /mnt/probe', status=1)
        guest.command('umount /mnt')
        check_sysfs(guest, 'sda2', {'mounted': 0})
    require(outside() == before, 'mount or file operations changed bytes outside Ext2')
    check_filesystem(image, entries[1], '.ext2', [executable('e2fsck'), '-fn'])
    print('PASS reserved-ext2: dup, unchanged GPT/ESP, reboot, rw, file I/O and e2fsck', flush=True)


def reserved_gpt(iso, folder, filesystem, *, cli=False):
    # QEMU ide-hd supports 512-byte logical sectors only.
    name = 'installer-write-gpt' if cli else 'reserved-gpt'
    image = folder / f'{name}.img'
    make_disk(image, 'dos', 512, filesystem, size_mib=8706)
    size = image.stat().st_size
    start, end = 34 * 512, size - 33 * 512
    with image.open('r+b') as disk:
        disk.write(b'SZPONT-GPT-SCRATCH\0')
        for pos in (start, end - 512):
            disk.seek(pos)
            disk.write(b'\xa5' * 512)
    original = digest(image, start, end - start)
    disks = [image]
    if cli:
        neighbor = folder / 'installer-neighbor.img'
        neighbor_id, _ = make_disk(neighbor, 'dos', 512, filesystem)
        neighbor_hash = digest(neighbor, 0, neighbor.stat().st_size)
        disks.append(neighbor)

    with Guest(iso, name, disks, 512) as guest:
        if cli:
            check_sysfs(guest, 'sda', {'partition_table': 'mbr'})
            check_sysfs(guest, 'sdb', {'partition_table': 'mbr'})
            command = 'szpontinstall --write-gpt --disk /dev/sda --confirm-erase /dev/sda'
            guest.command(command + '1', status=2)
            guest.command(command + ' --dry-run', status=2)
            refusal = guest.command(command.replace('sda', 'sda1'), status=1)
            require('select a whole disk' in refusal, refusal)
            guest.command('mount -t ext2 -o ro /dev/sda2 /mnt')
            refusal = guest.command(command, status=1)
            require('is mounted' in refusal, refusal)
            guest.command('umount /mnt')
            text = guest.command(command)
            require('written and verified' in text and 'No filesystems created' in text and 'Reboot' in text, text)
            refusal = guest.command(command, status=1)
            require('stale partition table' in refusal, refusal)
        else:
            text = guest.command('blockcheck write-gpt')
            require('GPT_WRITE_PASS' in text, text)
        check_sysfs(guest, 'sda', {'partition_table': 'stale'})
        listing = guest.command('szpontinstall --list --disk /dev/sda')
        require('partition_table=stale ' in listing and not re.search(r'/dev/sda\d', listing), listing)
        if cli:
            check_sysfs(guest, 'sdb', {'partition_table': 'mbr'})
        refusal = guest.command('szpontinstall --dry-run --disk /dev/sda', status=1)
        require('stale partition table' in refusal, refusal)
    require(image.stat().st_size == size and digest(image, start, end - start) == original,
            'reserved disk changed outside GPT')
    with image.open('rb') as disk:
        primary = disk.read(start)
        disk.seek(end)
        entries = validate_gpt(primary + disk.read(), 512, size // 512,
                               [(2048, 513 * 2048), (513 * 2048, 8705 * 2048)])
    if cli:
        require(digest(neighbor, 0, neighbor.stat().st_size) == neighbor_hash, 'installer modified sdb')
        with Guest(iso, name + '-reboot', disks, 512) as guest:
            check_installed_gpt(guest, size, entries)
            check_sysfs(guest, 'sdb', {'partition_table': 'mbr'})
            check_sysfs(guest, 'sdb2', {'partuuid': neighbor_id, 'start': 10 * 2048, 'size': 32 * 2048})
        require(digest(neighbor, 0, neighbor.stat().st_size) == neighbor_hash, 'reboot modified sdb')
        print(f'PASS {name}: stale -> gpt, devfs sizes, sysfs LBAs/PARTUUIDs and isolated MBR disk', flush=True)
    print(f'PASS {name}: GPT copies, CRCs, PMBR and unchanged payload', flush=True)
    if not cli:
        reserved_ext2(iso, image, entries)


def deploy_system(iso, folder):
    image = folder / 'deploy.img'
    with image.open('wb') as disk:
        disk.truncate(8706 * MIB)
    with Guest(iso, 'deploy', [image], 512) as guest:
        command = 'szpontinstall --deploy --disk /dev/sda --confirm-erase /dev/sda'
        text = guest.command(command, timeout=180)
        require('Verifying live system files' in text and 'System deployed and verified.' in text
                and 'not bootable yet' in text, text)
        check_sysfs(guest, 'sda2', {'mounted': 0})
        guest.command('mount -t ext2 -o ro /dev/sda2 /mnt')
        guest.command(command, status=1)
        require('installed-shell' in guest.command('/mnt/bin/sh -c "echo installed-shell"').splitlines(), text)
        require('System Startup' in guest.command('cat /mnt/etc/rc; echo'), 'missing startup script')
        require('szpontinstall.commit' not in guest.command('ls /mnt/etc'), 'unexpected deployment commit')
        require('libpthread.so' in guest.command('ls /mnt/lib'), 'missing installed symlink')
        guest.command('umount /mnt')
    print('PASS deploy: verified CLI system, read-only remount and mounted disk refusal', flush=True)


def check_prepared_filesystems(image, entries):
    subprocess.run([executable('sfdisk'), '--verify', image], check=True, timeout=15)
    check_filesystem(image, entries[0], '.fat', [executable('fsck.fat'), '-n'])
    check_filesystem(image, entries[1], '.ext2', [executable('e2fsck'), '-fn'])


def prepare_blank_disk(iso, folder):
    image = folder / 'prepare-blank.img'
    size = 8706 * MIB
    with image.open('wb') as disk:
        disk.truncate(size)
    with Guest(iso, 'prepare-blank', [image], 512) as guest:
        check_sysfs(guest, 'sda', {'partition_table': 'unrecognized'})
        text = guest.command('szpontinstall --prepare-disk --disk /dev/sda --confirm-erase /dev/sda',
                             timeout=180)
        require('ready for immediate use' in text and 'Reboot required' not in text, text)
        entries = prepared_gpt(image)
        check_installed_gpt(guest, size, entries)
        guest.command('mount -t ext2 -o rw /dev/sda2 /mnt')
        require('/dev/sda2 on /mnt type ext2 (rw)' in guest.command('mount'), 'Ext2 not mounted rw')
        guest.command('echo live-install-marker > /mnt/probe')
        guest.command('umount /mnt')
        check_sysfs(guest, 'sda2', {'mounted': 0})
    with Guest(iso, 'prepare-blank-reboot', [image], 512) as guest:
        check_installed_gpt(guest, size, entries)
        guest.command('mount -t ext2 -o ro /dev/sda2 /mnt')
        require('live-install-marker' in guest.command('cat /mnt/probe').splitlines(), 'marker lost on reboot')
        guest.command('umount /mnt')
    check_prepared_filesystems(image, entries)
    print('PASS prepare-blank: immediate GPT publication, FAT32, rw Ext2 and cold-boot marker', flush=True)


def prepare_disk(iso, folder, filesystem):
    image, small = folder / 'prepare.img', folder / 'small.img'
    make_disk(image, 'dos', 512, filesystem, size_mib=8706)
    make_disk(small, 'dos', 512, filesystem)
    size = image.stat().st_size
    original = digest(image, 0, size)
    neighbor = digest(small, 0, small.stat().st_size)
    args = 'szpontinstall --prepare-disk --disk /dev/sda'
    command = args + ' --confirm-erase /dev/sda'
    with Guest(iso, 'prepare-refusals', [image, small], 512) as guest:
        guest.command(args, status=2)
        guest.command(args + ' --confirm-erase /dev/sdb', status=2)
        for cmd, reason in [('blockcheck prepare-user', 'requires root (EUID 0)'),
                            ('blockcheck prepare-busy', 'cannot reserve whole disk'),
                            (command.replace('sda', 'sda1'), 'select a whole disk'),
                            (command.replace('sda', 'sdb'), 'insufficient capacity')]:
            text = guest.command(cmd, status=1)
            require(reason in text, text)
        guest.command('mount -t ext2 -o ro /dev/sda2 /mnt')
        require('is mounted' in guest.command(command, status=1), 'mounted disk not rejected')
        guest.command('umount /mnt')
    require(digest(image, 0, size) == original, 'refused preparation modified target')
    # Fail publication of the main BPB after verified GPT and secondary FAT metadata.
    root_before = digest(image, 513 * MIB, 8192 * MIB)
    with Guest(iso, 'prepare-failure', [image], 512, fail_write_lba=2048) as guest:
        text = guest.command(command, status=1)
        require('FAT32: boot sector write failed' in text and 'partially modified' in text
                and 'Ext2: formatting' not in text and 'disk prepared' not in text, text)
    require(digest(image, 513 * MIB, 8192 * MIB) == root_before, 'Ext2 changed after FAT32 error')
    with Guest(iso, 'prepare-disk', [image, small], 512) as guest:
        text = guest.command(command, timeout=180)
        require(re.search(r'GPT: writing.*FAT32: formatting.*Ext2: formatting.*disk prepared', text, re.S)
                and 'System and boot files still need to be copied' in text
                and 'Reboot required' in text and 'ready for immediate use' not in text, text)
        check_sysfs(guest, 'sda', {'partition_table': 'stale'})
        require('stale partition table' in guest.command(command, status=1), 'repeated preparation')
    require(digest(small, 0, small.stat().st_size) == neighbor, 'preparation modified neighbor')
    check_prepared_filesystems(image, prepared_gpt(image))
    print('PASS prepare-disk: reboot-required fallback, write-free refusals and FAT32 failure', flush=True)


def installer_prepare(iso, folder, filesystem):
    prepare_blank_disk(iso, folder)
    prepare_disk(iso, folder, filesystem)


def installer_preflight(folder, parser, sector, total):
    image = folder / 'preflight.img'
    size = sector * total
    with image.open('w+b', buffering=0) as disk:
        disk.truncate(size)
        disk.write(b'original disk')
        before = digest(image, 0, size)
        for case, reason in [('fat-allocation', 'FAT32: out of memory'),
                             ('entropy', 'Ext2: cannot generate filesystem UUID'),
                             ('allocation', 'Ext2: out of memory'), ('gpt', None),
                             ('write-gpt', None), ('write-fat', None), ('write-ext', None),
                             ('existing', None), ('wrong-uuid', None), ('success', None)]:
            if case in ('wrong-uuid', 'success'):
                for name, number, start, length in [('esp', 1, 1, 512), ('root', 2, 513, 8192)]:
                    (folder / name / 'queue').mkdir(parents=True)
                    attrs = {'parent': 'sda', 'partition': number, 'start': start * 2048,
                             'size': length * 2048, 'ro': 0, 'queue/logical_block_size': sector}
                    for key, value in attrs.items():
                        (folder / name / key).write_text(f'{value}\n')
            result = subprocess.run([parser, 'installer', case, str(sector), str(total)], cwd=folder,
                                    stdin=disk, capture_output=True, text=True, timeout=120)
            require(result.returncode == 0, f'{case}: {result.stderr} {result.stdout}')
            require(('ready for immediate use' in result.stdout) == (case == 'success'), result.stdout)
            if case in ('existing', 'wrong-uuid'):
                require('Reboot required' in result.stdout, result.stdout)
            if case in ('wrong-uuid', 'success'):
                for name in ('esp', 'root'):
                    shutil.rmtree(folder / 'block' / name)
                (folder / 'block/sda/partition_table').write_text('unrecognized\n')
            if reason:
                require(result.stderr.strip() == f'szpontinstall: /dev/sda: {reason}' and
                        result.stdout.strip() == 'installer writes=0', result.stderr + result.stdout)
                require(image.stat().st_size == size and digest(image, 0, size) == before,
                        f'{case}: disk changed during filesystem preparation')
        for group in (0, 1, 3, 5, 7, 9, 25, 27, 49):
            disk.seek((513 + group * 128) * MIB + (104 if group else 1128))
            fsid = uuid.UUID(bytes=disk.read(16))
            require(fsid == uuid.UUID(bytes=b'\xff' * 16, version=4), f'Ext2 UUID group {group}')
    image.unlink()
    print(f'PASS installer preflight ({sector} B): zero writes, SHA-256, UUID copies', flush=True)


def installer_host(folder, parser, iso):
    # QEMU's ide-hd rejects 4Kn. Exercise the same CLI against a sysfs fixture
    # with a partition whose name and directory order do not imply its parent.
    source = Path(__file__).resolve().parents[1] / 'userland/szpontinstall/szpontinstall.c'
    core = source.parents[1] / 'lib/libszpontinstall/src'
    binary = folder / 'szpontinstall'
    subprocess.run(shlex.split(os.environ.get('CC', 'cc')) + ['-std=c17', '-D_DEFAULT_SOURCE',
                   *framework_includes(source.parents[2]), '-include', source.parents[2] / 'libc/include/crypt.h', '-idirafter', source.parents[2] / 'kernel/include/uapi',
                   '-DBLOCK_ROOT="block"', source, core / 'install_engine.c', core / 'install_gpt.c',
                   core / 'install_gpt_io.c', core / 'install_io.c',
                   core / 'install_fat32.c', core / 'install_ext2.c',
                   core / 'install_deploy.c', core / 'install_boot.c',
                   source.with_name('install_interactive.c'), core / 'install_progress.c',
                   core / 'install_preview.c', *installer_support(source.parents[2]), '-o', binary], check=True)
    root = folder / 'block'

    def run(*args, status=0):
        result = subprocess.run([binary, *args], cwd=folder, text=True, capture_output=True, timeout=5)
        require(result.returncode == status, f'{args}: {result.returncode}: {result.stderr} {result.stdout}')
        return result

    require('Exit: 0' in run('--help').stdout, 'help without sysfs')
    run('--verify-source', '--disk', '/dev/sda', status=2)
    target, confirm = ('--disk', '/dev/sda'), ('--confirm-erase', '/dev/sda')
    for write in ('--write-gpt', '--prepare-disk', '--deploy', '--install'):
        full = (write, *target, *confirm)
        for invalid in [(write,), (write, *target), (write, *confirm), (*target, *confirm),
                        (*full, '--write-gpt'), (*full, '--prepare-disk'), (*full, '--deploy'),
                        (*full, '--install'), (*full, *target),
                        (*full, *confirm), ('--list', *full), (*full, '--dry-run'),
                        (*full[:-1], '/dev/sda1'), (*full[:-1], '/dev/SDA'),
                        full[:-1], ('--dry-run', *target, *confirm)]:
            run(*invalid, status=2)
    require('cannot enumerate' in run('--list', status=1).stderr, 'missing sysfs')
    root.mkdir()
    require('No disks detected' in run('--list').stdout, 'no disks')
    for name, attrs in [('sdb', {'size': '98304', 'queue/logical_block_size': '4096'}),
                        ('sda', {}), ('child', {'parent': 'sdb', 'partition': '7', 'start': '2048',
                                                'size': '3072', 'ro': '1'})]:
        (root / name / 'queue').mkdir(parents=True)
        for key, value in attrs.items():
            (root / name / key).write_text(value + '\n')
    text = run('--disk', '/dev/sdb').stdout
    require('/dev/sda' not in text and '/dev/sdb  48 MiB' in text and 'sector=4096 B' in text
            and 'mounted=unknown  partition_table=unknown' in text
            and 'model=unknown' in text and '/dev/child  1.5 MiB  ro' in text
            and 'partition=7  start=1 MiB' in text and 'PARTUUID=unknown' in text, text)
    for table, mounted in [('gpt-extra', '00'), ('gpt\0bad', '0\0bad'), ('gpt\nmbr', '2'), ('x' * 40, '1 ' )]:
        (root / 'sdb/partition_table').write_text(table + '\n')
        (root / 'sdb/mounted').write_text(mounted + '\n')
        text = run('--disk', '/dev/sdb').stdout
        require('mounted=unknown  partition_table=unknown' in text, text)
    for table in ('stale', 'io-error', 'incomplete'):
        (root / 'sdb/partition_table').write_text(table + '\n')
        require(f'partition_table={table}' in run('--list').stdout, table)
    require('invalid argument' in run('--disk', status=2).stderr, 'missing argument diagnostic')
    require('disk not found' in run('--disk', '/dev/child', status=1).stderr, 'partition as disk')
    run('--list', '--list', status=2)
    run('--disk', '/dev/../sdb', status=2)
    run('--disk', '/dev/missing', status=1)

    args = ('--dry-run', '--disk', '/dev/sda')
    for invalid in [('--dry-run',), (*args, '--list'), ('--list', *args), (*args, '--dry-run'),
                    (*args, '--disk', '/dev/sdb'), ('--dry-run', '--disk', 'sda')]:
        run(*invalid, status=2)
    for name, reason in [('child', 'partition'), ('missing', 'not found')]:
        require(reason in run('--dry-run', '--disk', '/dev/' + name, status=1).stderr, reason)

    def set_attr(key, value):
        (root / 'sda' / key).write_text(f'{value}\n')

    for key, value in [('ro', 0), ('mounted', 0), ('partition_table', 'unrecognized')]:
        set_attr(key, value)
    for sector, backup in [(512, 33), (4096, 5)]:
        set_attr('queue/logical_block_size', sector)
        ratio = sector // 512
        minimum = 8705 * MIB // sector + backup
        for total in (minimum, 8706 * MIB // sector, ((1 << 64) - 1) // sector):
            set_attr('size', total * ratio)
            if total == minimum:
                installer_preflight(folder, parser, sector, total)
            text = run(*args).stdout
            ranges = check_plan(text, sector, total)
            generated_gpt(parser, iso, folder, sector, total, ranges)
            require('Unrecognized contents; disk may contain data' in text
                    and text == run('--disk', '/dev/sda', '--dry-run').stdout, text)
        for total in (1, minimum - 1):
            set_attr('size', total * ratio)
            require('insufficient capacity' in run(*args, status=1).stderr, 'undersized disk')
    set_attr('size', 8706 * 2048)
    for table in ('mbr', 'gpt'):
        set_attr('partition_table', table)
        require(f'Existing valid partition table: {table}' in run(*args).stdout, table)
    for key, value, reason in [('mounted', '1', 'mounted'), ('mounted', '', 'mount state'),
                               ('ro', '1', 'read-only'), ('ro', '2', 'access mode'),
                               ('size', 8706 * 2048 + 1, 'geometry'), ('size', 1 << 55, 'size'),
                               ('size', (1 << 64) - 1, 'size'), ('size', 1 << 64, 'size'),
                               ('queue/logical_block_size', 1536, 'logical sector'),
                               ('partition_table', '', 'unknown partition table'),
                               *(( 'partition_table', t, t) for t in ('rejected', 'gpt-degraded', 'io-error', 'incomplete', 'stale'))]:
        old = (root / 'sda' / key).read_text().strip()
        set_attr(key, value)
        result = run(*args, status=1)
        require(reason in result.stderr and not result.stdout, result)
        set_attr(key, old)

    def check(path, value, *expected):
        (root / path).write_text(value + '\n')
        text = run('--disk', '/dev/sdb').stdout
        require(all(field in text for field in expected), f'{path}={value!r}: {text}')

    for value in ('', '  ', 'x' * 41, 'A\tB', 'A\r', 'A\nB', 'A\x1b[31m', 'A\x7f', 'A\0B'):
        check('sdb/model', value, 'model=unknown')
    for model in ('QEMU HARDDISK', 'ATA SSD-1.0 (SATA/600)', 'A' * 40):
        check('sdb/model', model, f'model={model}\n')
    for bad in ('0', '-1', '+1', '01', ' 8', '8 ', '8x', '8\0', '9' * 80, str(1 << 64)):
        check('child/partition', bad, 'partition=unknown')
        check('child/start', bad, 'start=unknown')
        check('sdb/size', bad, '/dev/sdb  unknown')
    check('sdb/queue/logical_block_size', '512', 'sector=512 B')
    maximum = (1 << 55) - 1
    check('sdb/size', str(maximum), '/dev/sdb  16 EiB')
    check('sdb/size', str(maximum + 1), '/dev/sdb  unknown')
    check('child/start', str(maximum - 1), '/dev/child  unknown', 'start=unknown')
    check('sdb/size', '98303', '/dev/sdb  48 MiB')
    for bad in ('256', '1536', '8192', '0512', '512 B', str(1 << 64)):
        check('sdb/queue/logical_block_size', bad, 'sector=unknown')
    check('sdb/queue/logical_block_size', '4096', '/dev/sdb  unknown')
    check('sdb/size', '98304', '/dev/sdb  48 MiB')
    check('child/start', '1', 'start=unknown')
    check('child/start', '95240', '/dev/child  unknown', 'start=unknown')
    check('child/start', '95232', 'start=46.5 MiB')
    check('child/size', '3071', '/dev/child  unknown')
    check('child/size', '3072', '/dev/child  1.5 MiB')
    check('child/queue/logical_block_size', '512', 'ro  sector=unknown')
    check('child/queue/logical_block_size', '4096', 'ro  sector=4096 B')
    check('child/ro', '00', 'access unknown')

    guid = '12345678-9abc-def0-1234-56789abcdef0'
    check('sdb/partition_table', 'gpt', 'partition_table=gpt')
    check('child/partition', '8193', 'partition=unknown')
    check('child/partition', '8192', 'partition=8192 ')
    for bad in (guid[:-1], guid + '0', guid.replace('-', '_'), guid.replace('f', 'g'),
                str(uuid.UUID(int=0)), guid + '\0x', 'abcd1234-04'):
        check('child/partuuid', bad, 'PARTUUID=unknown')
    check('child/partuuid', guid, f'PARTUUID={guid}')
    check('sdb/partition_table', 'mbr', 'partition=unknown', 'PARTUUID=unknown')
    check('child/partition', '4', 'partition=4 ', 'PARTUUID=unknown')
    for bad in ('00000000-04', 'abcd1234-03', 'abcd1234-05', 'abcd1234-4', 'abcdefgh-04', 'abcd1234_04'):
        check('child/partuuid', bad, 'PARTUUID=unknown')
    check('child/partuuid', 'abcd1234-04', 'PARTUUID=abcd1234-04')
    (root / 'child/partuuid').unlink()
    check('child/partition', '1', 'partition=1 ', 'PARTUUID=unknown')

    orphan = root / 'orphan'
    orphan.mkdir()
    for key, value in [('parent', 'missing'), ('parent', 'sdb\nextra'), ('parent', '../sdb'),
                       ('partition', ''), ('start', '\0'), ('partuuid', 'x' * 100)]:
        (orphan / key).write_text(value)
        run('--disk', '/dev/orphan', status=1)
        require('Parent disk unavailable:\n  |- /dev/orphan' in run('--list').stdout, key)
        require('/dev/orphan' not in run('--disk', '/dev/sdb').stdout, key)
        (orphan / key).unlink()
    (orphan / 'partition').mkdir()  # read(2) fails with EISDIR even as root
    result = run('--disk', '/dev/orphan', status=1)
    require('cannot read block/orphan/partition' in result.stderr, result.stderr)
    (root / 'bad\x1bname').mkdir()
    result = run('--list')
    require('invalid device name' in result.stderr and '\x1b' not in result.stdout + result.stderr, result)
    print('PASS installer: metadata, geometry, GPT/MBR IDs, orphans, read errors and exit codes', flush=True)


def installer_guest(iso, folder, filesystem):
    images = [folder / f'installer-{letter}.img' for letter in 'abc']
    a, _ = make_disk(images[0], 'dos', 512, filesystem)
    b, _ = make_disk(images[1], 'gpt', 512, filesystem, size_mib=64)
    make_disk(images[2], 'gpt', 512, filesystem, size_mib=8706)
    originals = [digest(p, 0, p.stat().st_size) for p in images]
    with Guest(iso, 'installer', images, 512) as guest:
        reservation = guest.command('blockcheck reserve')
        capacity = images[0].stat().st_size
        require('RESERVATION_PASS' in reservation and
                f'RESERVED_INFO 512 {capacity // 512} {capacity}' in reservation.splitlines(), reservation)
        text = guest.command('szpontinstall --list')
        first, sep, second = text.partition('/dev/sdb  64 MiB')
        require(sep and '/dev/sda  48 MiB' in first and text.count('model=QEMU HARDDISK') == 3, text)
        second = second.partition('/dev/sdc ')[0]
        for section, name, ident, count in ((first, 'sda', a, 4), (second, 'sdb', b, 2)):
            table = 'mbr' if name == 'sda' else 'gpt'
            require(f'mounted=0  partition_table={table} ' in section, section)
            require(re.findall(r'\|- /dev/(\w+)', section) == [f'{name}{i}' for i in range(1, count + 1)]
                    and f'PARTUUID={ident}' in section and f'/dev/{name}2  32 MiB  rw  sector=512 B' in section
                    and 'partition=2  start=10 MiB' in section, section)
        filtered = guest.command('szpontinstall --list --disk /dev/sdb')
        require('/dev/sda' not in filtered and f'PARTUUID={b}' in filtered, filtered)
        guest.command('mount -t ext2 -o ro /dev/sdb2 /mnt')
        for dev, state in [('sda', '0'), ('sdb', '1'), ('sdb1', '0'), ('sdb2', '1')]:
            require(state in guest.command(f'cat /sys/class/block/{dev}/mounted').splitlines(), dev)
        mounted = guest.command('szpontinstall --disk /dev/sdb')
        require('mounted=1  partition_table=gpt ' in mounted and 'mounted=1  partition=2 ' in mounted, mounted)
        guest.command('umount /mnt')
        require('0' in guest.command('cat /sys/class/block/sdb/mounted').splitlines(), 'still mounted')
        require('mounted=0  partition_table=gpt ' in guest.command('szpontinstall --list'), 'stale mount')
        command = 'szpontinstall --dry-run --disk /dev/sdc'
        plan = guest.command(command)
        require('Existing valid partition table: gpt' in plan, plan)
        check_plan(plan, 512, 8706 * 2048)
        guest.command('mount -t ext2 -o ro /dev/sdc2 /mnt')
        require('is mounted' in guest.command(command, status=1), 'mounted disk accepted')
        guest.command('umount /mnt')
        require('Usage:' in guest.command('szpontinstall --help'), 'help')
        default = guest.command('szpontinstall')
        require('Usage:' in default and '/dev/sda1' in default, default)
        guest.command('szpontinstall --disk /dev/sdz', status=1)
        guest.command('szpontinstall --disk /dev/sda1', status=1)
        guest.command('szpontinstall --bad', status=2)
        guest.command('szpontinstall --disk', status=2)
    require(originals == [digest(p, 0, p.stat().st_size) for p in images], 'installer modified disk')
    print('PASS installer: AHCI hierarchy, models, filter, arguments and whole-image SHA256', flush=True)


def stale_disks(iso, folder, filesystem, binary):
    size = 8706 * MIB
    for sector in (512, 4096):
        for status, count in [('unrecognized', 0), ('mbr', 4)]:
            name = f'stale-{status}-{sector}'
            image = folder / f'{name}.img'
            if count:
                partuuid, _ = make_disk(image, 'dos', sector, filesystem, size_mib=size // MIB)
            else:
                with image.open('xb') as disk:
                    disk.truncate(size)
                partuuid = ''
            host_check(binary, iso, name, image, sector, count, partuuid, status, fault='stale:replace')
            # Only a fresh registry should discover the replacement partitions.
            with image.open('rb') as disk:
                primary = disk.read(2 * sector + 16384)
                disk.seek(size - sector - 16384)
                raw = primary + disk.read()
            mib = MIB // sector
            entries = validate_gpt(raw, sector, size // sector, [(mib, 513 * mib), (513 * mib, 8705 * mib)])
            host_check(binary, iso, name + '-reboot', image, sector, 2, entries[1][2], 'gpt',
                       readonly=True, fault=f'installer:{entries[0][2]}')
            image.unlink()
        print(f'PASS stale maps {sector}: empty and MBR disks, boot-only GPT discovery', flush=True)


def valid_disks(iso, folder, filesystem, binary):
    for scheme in ("gpt", "dos"):
        for sector in (512, 4096):
            name = f"{scheme}-{sector}"
            image = folder / f"{name}.img"
            partuuid, fsuuid = make_disk(image, scheme, sector, filesystem)
            neighbor = digest(image, 10 * MIB, 32 * MIB)
            metadata = (digest(image, 0, MIB), digest(image, 46 * MIB, 2 * MIB))
            count = 4 if scheme == "dos" else 2
            run_guest = iso is not None and sector == 512  # QEMU AHCI rejects 4Kn.
            if run_guest:
                with Guest(iso, name, [image], sector, cpus=1) as guest:
                    for number in range(1, count + 1):
                        require(str(number) in guest.command(f"cat /sys/class/block/sda{number}/partition").splitlines(), "partition number")
                    require(str(sector) in guest.command("cat /sys/class/block/sda1/queue/logical_block_size").splitlines(), "logical sector size")
                    require("PARTITIONCHECK_PASS" in guest.command(f"blockcheck partition /dev/sda1 /dev/sda2 /dev/sda {sector} {MIB // sector}"), "partition I/O")
                    identifiers(guest, "sda", partuuid, fsuuid)
            status = 'mbr' if scheme == 'dos' else 'gpt'
            host_check(binary, iso, name, image, sector, count, partuuid, status)
            if scheme == 'gpt':
                for target in ('pmbr', 'primary', 'entries', 'backup-entries', 'backup', 'partial', 'driver-error'):
                    host_check(binary, iso, f'{name}-{target}', image, sector, count, partuuid,
                               status, fault='stale:' + target)
            require(digest(image, 10 * MIB, 32 * MIB) == neighbor, "adjacent partition changed")
            require(metadata == (digest(image, 0, MIB), digest(image, 46 * MIB, 2 * MIB)), "partition metadata changed")
            with image.open("rb") as disk:
                for offset in (MIB, 9 * MIB - sector):
                    disk.seek(offset)
                    require(disk.read(sector) == b"\x5a" * sector, "partition endpoint write missing")
            # Break a different primary GPT structure in each geometry. Discover
            # the same partition after moving the image to the second SATA port.
            spare = folder / f"spare-{name}.img"
            with spare.open("xb") as disk:
                disk.truncate(8 * MIB)
            host_check(binary, iso, f'spare-{name}', spare, sector, 0, '', 'unrecognized')
            if scheme == "gpt":
                change_gpt(image, sector, "primary-crc" if sector == 512 else "primary-table")
            if run_guest:
                with Guest(iso, f"{name}-reordered", [spare, image], sector) as guest:
                    listing = guest.command('szpontinstall --list')
                    require('partition_table=unrecognized ' in listing, listing)
                    if scheme == "gpt":
                        require('partition_table=gpt-degraded ' in listing, listing)
                        require("GPT: sdb using backup table" in guest.boot, "backup GPT was not used")
                    identifiers(guest, "sdb", partuuid, fsuuid)
            else:
                host_check(binary, iso, f"{name}-backup", image, sector, count, partuuid,
                           'gpt-degraded' if scheme == 'gpt' else 'mbr')
            print(f"PASS {name}: endpoints, bounds, mounted aliases, neighbor SHA256, mount/write race"
                  + (", identifiers, disk order (QEMU 1/4 CPU)" if run_guest else " (host)"), flush=True)


def detached_discovery(binary, sector, gpt, mbr, variants):
    # Read expectations from the intact fixtures, including sfdisk's usable range.
    with gpt.open('rb') as disk:
        disk.seek(sector + 40)
        first, last = struct.unpack('<QQ', disk.read(16))
        ids = []
        for i in range(2):
            disk.seek(2 * sector + i * 128 + 16)
            ids.append(str(uuid.UUID(bytes_le=disk.read(16))))
    with mbr.open('rb') as disk:
        disk.seek(440)
        signature, = struct.unpack('<I', disk.read(4))
        ids.extend(f'{signature:08x}-{i:02x}' for i in range(1, 5))
    require(gpt.stat().st_size == mbr.stat().st_size, 'discovery fixture geometry')
    args = [binary, 'discover', str(sector), gpt, mbr, str(first), str(last + 1), *ids]
    for change, image in variants.items():
        args.extend([change, image])
    result = subprocess.run(args, text=True, capture_output=True, timeout=15)
    require(result.returncode == 0, f'detached discovery {sector}: {result.stderr}')
    print(f'PASS detached discovery {sector}: GPT/MBR reuse, recovery and publication isolation', flush=True)


def damaged_disks(iso, folder, filesystem, binary):
    for sector in (512, 4096):
        base = folder / f"damaged-base-{sector}.img"
        partuuid, _ = make_disk(base, "gpt", sector, filesystem)
        last = base.stat().st_size // sector - 1
        for lba in (0, 1, 2, last - 1, last):
            host_check(binary, iso, f'io-{sector}-{lba}', base, sector, 0, partuuid, 'io-error',
                       readonly=True, fault=f'read:{lba}')
        # Scratch, staging, both GPT copies, final children, both nodes, then publication.
        for fault in ('alloc:1', 'alloc:2', 'alloc:3', 'alloc:4', 'alloc:5', 'alloc:6', 'alloc:7', 'register'):
            host_check(binary, iso, f'{fault.replace(":", "-")}-{sector}', base, sector, 0, partuuid,
                       'incomplete', readonly=True, fault=fault)
        statuses = {'backup-crc': 'gpt-degraded', 'readonly': 'gpt'}
        changes = ("both-crc", "both-tables", "overlap", "outside", "mismatch", "backup-crc", "readonly")
        variants = {}
        for batch in range(0, len(changes), 5):
            cases = changes[batch:batch + 5]
            images = []
            for change in cases:
                image = folder / f"{change}-{sector}.img"
                shutil.copyfile(base, image)
                change_gpt(image, sector, change)
                variants[change] = image
                images.append(image)
            originals = [digest(image, 0, image.stat().st_size) for image in images]
            for image, change in zip(images, cases):
                host_check(binary, iso, f"{change}-{sector}", image, sector,
                           2 if change in statuses else 0, partuuid, statuses.get(change, 'rejected'), readonly=True)
            if iso is not None and sector == 512:
                with Guest(iso, f"damaged-{sector}-{batch}", images, sector) as guest:
                    listing = guest.command('szpontinstall --list')
                    require(re.findall(r'partition_table=(\S+)', listing) ==
                            [statuses.get(case, 'rejected') for case in cases], listing)
                    if 'readonly' in cases:
                        require('/dev/sdb1  8 MiB  ro' in listing, listing)
                    else:
                        require(listing.count('No partitions detected; disk contents unknown.') == len(images)
                                and 'empty' not in listing.lower() and 'safe' not in listing.lower(), listing)
                    for index, change in enumerate(cases):
                        name = "sd" + chr(ord('a') + index)
                        if change in ("backup-crc", "readonly"):
                            guest.command(f"cat /sys/class/block/{name}1/partition")
                            if change == "readonly":
                                require("1" in guest.command(f"cat /sys/class/block/{name}1/ro").splitlines(), "read-only attribute")
                                require("READONLYCHECK_PASS" in guest.command(f"blockcheck readonly /dev/{name}1"), "read-only write rejection")
                        else:
                            require(f"rejected partition table on {name}" in guest.boot, f"accepted damaged GPT: {change}")
                            require(f"{name}1" not in guest.command("ls /sys/class/block").split(),
                                    f"published partition from damaged GPT: {change}")
            require(originals == [digest(image, 0, image.stat().st_size) for image in images], "damaged/readonly disk was modified")
        detached_discovery(binary, sector, base, folder / f'dos-{sector}.img', variants)
        subprocess.run([binary.with_name('runtime_partitions-regression'), str(sector), str(last + 1),
                        base, folder / f'dos-{sector}.img',
                        *(image for change, image in variants.items() if change != 'readonly')],
                       check=True, timeout=15)
        print(f"PASS damaged GPT {sector}: header/table CRC, overlap, bounds, copies, readonly", flush=True)


def ambiguous_disks(iso, folder, filesystem):
    first, second = folder / "duplicate-a.img", folder / "duplicate-b.img"
    partuuid, fsuuid = make_disk(first, "gpt", 512, filesystem)
    shutil.copyfile(first, second)
    with Guest(iso, "ambiguous", [first, second], 512) as guest:
        for selector in (f"PARTUUID={partuuid}", f"UUID={fsuuid}", "LABEL=PartitionTest"):
            text = guest.command(f"mount -t ext2 {selector} /mnt", status=1)
            require("ambiguous device identifier" in text, "duplicate identifier was not rejected")
        require("ext2" not in guest.command("mount"), "ambiguous volume mounted")
    print("PASS ambiguous PARTUUID, UUID and LABEL", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("iso", type=Path, nargs="?", help="CLI ISO for the full suite")
    mode.add_argument("--prepare-only", type=Path, metavar="ISO", help="test installer disk preparation with the CLI ISO")
    mode.add_argument("--host-only", action="store_true", help="run fast partition parser checks without QEMU")
    args = parser.parse_args()
    try:
        check_tools("partitions-host" if args.host_only else "partitions")
    except DependencyError as exc:
        parser.exit(1, f"{exc}\n")
    iso = None if args.host_only else (args.prepare_only or args.iso).resolve(strict=True)
    with tempfile.TemporaryDirectory(prefix="partitions-", dir=iso.parent if iso else None) as tmp:
        folder = Path(tmp)
        filesystem = folder / "filesystem.img"
        make_ext2_image(filesystem, 32, 4096, label="PartitionTest")
        if args.prepare_only:
            return installer_prepare(iso, folder, filesystem)
        binary = compile_host(folder)
        result = subprocess.run([binary, 'registration'], capture_output=True, text=True, timeout=15)
        require(result.returncode == 0, f'block registration: {result.stderr}')
        print('PASS block registration: validation, inheritance and publication failures', flush=True)
        result = subprocess.run([binary, 'batch'], capture_output=True, text=True, timeout=15)
        require(result.returncode == 0, f'partition preflight: {result.stderr}')
        for disk, reason in [('disk0', 'duplicate'), ('x' * 30, 'partition name too long'),
                             ('disk0', 'insufficient registry slots')]:
            require(result.stderr.count(f'cannot publish partitions on {disk}: {reason}') == 1,
                    f'partition preflight diagnostic: {result.stderr}')
        print('PASS partition preflight: sparse numbering, conflicts and aggregate capacity', flush=True)
        if iso is not None:
            generated_ext2(binary, folder)
            installer_host(folder, binary, iso)
            reserved_gpt(iso, folder, filesystem)
            reserved_gpt(iso, folder, filesystem, cli=True)
            installer_prepare(iso, folder, filesystem)
            deploy_system(iso, folder)
            installer_guest(iso, folder, filesystem)
        else:
            image = folder / 'installer.img'
            for sector in (512, 4096):
                total = 8706 * MIB // sector
                with image.open('wb') as disk:
                    disk.truncate(total * sector)
                generated_fat32(binary, image, sector, total)
        valid_disks(iso, folder, filesystem, binary)
        stale_disks(iso, folder, filesystem, binary)
        damaged_disks(iso, folder, filesystem, binary)
        if iso is not None:
            ambiguous_disks(iso, folder, filesystem)


if __name__ == "__main__":
    main()
