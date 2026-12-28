"""Compile the toolbar's SVG subset: absolute moveto + implicit lineto runs."""
from pathlib import Path
import re
import sys
import xml.etree.ElementTree as ET

namespace = '{http://www.w3.org/2000/svg}'
print('''#pragma once

namespace Szponter {
struct Segment { float x, y, end_x, end_y; };
namespace icons {''')
for source in sorted(Path(sys.argv[1]).glob('*.svg')):
    svg = ET.parse(source).getroot()
    if svg.tag != namespace + 'svg' or svg.attrib != {
        'viewBox': '0 0 20 20', 'fill': 'none', 'stroke': 'currentColor',
        'stroke-width': '1.6', 'stroke-linecap': 'round', 'stroke-linejoin': 'round'
    } or not len(svg):
        raise ValueError(f'{source}: unsupported SVG style or viewport')
    print(f'inline constexpr Segment {source.stem}[] = {{')
    for path in svg:
        if path.tag != namespace + 'path' or set(path.attrib) != {'d'} or len(path):
            raise ValueError(f'{source}: expected a plain path')
        data = path.attrib['d'].strip()
        if not data.startswith('M'):
            raise ValueError(f'{source}: absolute moveto required')
        for run in data.split('M')[1:]:
            coords = run.split()
            if len(coords) < 4 or len(coords) % 2 or not all(
                re.fullmatch(r'[0-9]+(?:\.[0-9]+)?', c) and float(c) <= 20 for c in coords
            ):
                raise ValueError(f'{source}: invalid polyline {run}')
            for i in range(0, len(coords) - 2, 2):
                print('    {' + ', '.join(coords[i:i + 4]) + '},')
    print('};')
print('} // namespace icons')
print('} // namespace Szponter')
