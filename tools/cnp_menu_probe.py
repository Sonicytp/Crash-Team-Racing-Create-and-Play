#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Create and Play: a report of the game's main menu, to place the Custom Content button below Pit Stop.

The native button is made by scripts/graphics_tab.py show_content (the Switch-only Wireless button): a menu
button whose "open level" names Octane/Octane_CnpContent0/Octane_CnpContent0, which the port's
loadMap2_VSC hook (gpu/shim/bbport_graphics_tab.cpp) turns into opening the Custom Content screen.
The main menu (ui/Octane_MainMenu.igz) lives in the 1.21 update archives, so its layout (which object
is Pit Stop, the buttons' positions and their up/down links) is read from your own game here.

usage: python tools/cnp_menu_probe.py <game folder: CUSA13795 with the 1.21 update merged> [--out DIR]

Writes DIR (default: ./cnp-menu-probe): the menu's files as the game has them, and report.txt. Nothing
in the game folder changes.
"""
import argparse
import struct
import sys
from contextlib import ExitStack
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / 'scripts'))

WANTED = ('ui/octane_mainmenu.igz', 'vsc/ui/octane_mainmenu/octane_mainmenu_root.igz', 'ui/octane_mainmenu_en.lng')


def floats(data, off, n=2):
    try:
        return struct.unpack_from(f'<{n}f', data, off)
    except struct.error:
        return ()


def report(blob, out):
    from igz_file import Igz
    igz = Igz(blob)
    lines = [f'{len(igz.objects())} objects, {len(igz.strings)} strings', '']
    rstt = set(igz.sites.get('RSTT', []))
    for off, kind in igz.objects():
        name = igz.string_at(off + 0x28) if off + 0x28 in rstt else ''
        extra = ''
        if 'Placeable' in kind or 'Button' in kind or kind.startswith('Comp'):
            extra = f' pos={floats(igz.data, off + 0x60)} alpha={floats(igz.data, off + 0xe0, 1)}'
        if 'Nav' in kind:
            try:
                extra += f' up=0x{igz.u64(off + 0x110):x} down=0x{igz.u64(off + 0x118):x}'
            except struct.error:
                pass
        lines.append(f'0x{off:06x} {kind:<40} {name}{extra}')
    lines += ['', 'Strings with Pit, Store, Shop, Wireless, Wumpa, Lobby:']
    for i, s in enumerate(igz.strings):
        if any(k in s.lower() for k in ('pit', 'store', 'shop', 'wireless', 'wumpa', 'lobby', 'octane/')):
            lines.append(f'  [{i}] {s}')
    (out / 'report.txt').write_text('\n'.join(lines), encoding='utf-8')
    return len(lines)


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__.split('\n\n')[0])
    p.add_argument('game', type=Path)
    p.add_argument('--out', type=Path, default=Path('cnp-menu-probe'))
    a = p.parse_args(argv)
    from graphics_tab import Archive, search_archives
    a.out.mkdir(parents=True, exist_ok=True)
    found = {}
    with ExitStack() as stack:
        for name in search_archives(a.game):
            path = a.game / 'archives' / name
            if not path.is_file():
                continue
            archive = Archive(path)
            stack.callback(archive.f.close)
            for i in range(len(archive.names)):
                low = archive.logical(i).lower()
                if low in WANTED and low not in found:
                    data = archive.read(i)
                    found[low] = name
                    target = a.out / name / low
                    target.parent.mkdir(parents=True, exist_ok=True)
                    target.write_bytes(data)
                    if low == WANTED[0]:
                        print(f'report: {report(data, a.out)} lines')
    for low in WANTED:
        print(f'{low}: {found.get(low, "NOT FOUND")}')
    print(f'Written to {a.out.resolve()}')
    return 0 if WANTED[0] in found else 1


if __name__ == '__main__':
    sys.exit(main())
