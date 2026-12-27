"""Build the native XDG clients' data from the checked-out freedesktop sources."""
import argparse
import json
from pathlib import Path
import re
import shutil
import xml.etree.ElementTree as ET

ports = Path(__file__).resolve().parents[1] / 'third_party'


def install(root):
    mime = root / 'usr/share/mime'
    (mime / 'packages').mkdir(parents=True, exist_ok=True)
    source = ports / 'shared-mime-info/data/freedesktop.org.xml.in'
    shutil.copyfile(source, mime / 'packages/freedesktop.org.xml')
    tables = {key: [] for key in ('types', 'globs2', 'aliases', 'subclasses')}
    for entry in ET.parse(source).getroot():
        name = entry.attrib['type']
        tables['types'].append(name)
        for child in entry:
            tag = child.tag.split('}')[-1]
            if tag == 'glob':
                weight = int(child.get('weight', '50'))
                flag = ':cs' if child.get('case-sensitive') == 'true' else ''
                tables['globs2'].append(f"{weight}:{name}:{child.attrib['pattern']}{flag}")
            elif tag == 'alias':
                tables['aliases'].append(f"{child.attrib['type']} {name}")
            elif tag == 'sub-class-of':
                tables['subclasses'].append(f"{name} {child.attrib['type']}")
    for table, rows in tables.items():
        (mime / table).write_text(''.join(row + '\n' for row in dict.fromkeys(rows)), encoding='utf-8')

    config = root / 'etc/xdg'
    (config / 'autostart').mkdir(parents=True, exist_ok=True)
    data = ports / 'xdg-user-dirs/data'
    for name in ('user-dirs.conf', 'user-dirs.defaults'):
        shutil.copyfile(data / name, config / name)
    shutil.copyfile(data / 'xdg-user-dirs.desktop', config / 'autostart/xdg-user-dirs.desktop')


def client_header(path):
    # Use the upstream CLI contract without shipping the shell backend probes.
    utils = ports / 'xdg-utils'
    common = (utils / 'scripts/xdg-utils-common.in').read_text()
    script = (utils / 'scripts/xdg-realpath.in').read_text()
    version = re.search(r'AC_INIT\(xdg-utils,\s*([\d.]+),', (utils / 'configure.ac').read_text())[1]
    option = re.search(r'^\s*(--get-backend)\)', script, re.M)[1]
    lines = [f'#define XDG_VERSION "{version}"', f'#define XDG_BACKEND_OPTION "{option}"']
    doc = ET.parse(utils / 'scripts/desc/xdg-realpath.xml')
    description = doc.findall("./refsect1[@id='description']/para")
    # Skip the shell-specific backend selection paragraph on the libc port.
    manual = [doc.findtext('./refnamediv/refpurpose'), 'SzpontOS backend: libc realpath(3).']
    manual.extend(' '.join(''.join(p.itertext()).split()) for p in description[1:])
    lines.append('#define XDG_REALPATH_MANUAL ' + json.dumps('\n\n'.join(manual)))
    for key in ('syntax', 'file_missing', 'operation_failed'):
        body = common.split(f'exit_failure_{key}()', 1)[1].split('\n}', 1)[0]
        status = int(re.search(r'\bexit (\d+)', body)[1])
        lines.append(f'#define XDG_{key.upper()} {status}')
    path.write_text('\n'.join(lines) + '\n')


if __name__ == '__main__':
    parser = argparse.ArgumentParser()
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument('--rootfs', type=Path)
    mode.add_argument('--header', type=Path)
    args = parser.parse_args()
    if args.rootfs:
        install(args.rootfs)
    else:
        client_header(args.header)
