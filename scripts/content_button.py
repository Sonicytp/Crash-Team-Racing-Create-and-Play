# SPDX-License-Identifier: GPL-2.0-or-later
"""Create and Play: the main menu's Custom Content button (scripts/graphics_tab.py show_content).

The button is the game's Open Level button (vsc Octane_Button_Open_Level) with its own copy of that graph:
the press goes straight to "load map" with the marker map Octane/Octane_CnpContent0, which the port's
loadMap2_VSC hook (gpu/shim/bbport_graphics_tab.cpp) turns into opening the Custom Content screen. The
native graph would fade the screen out and lock the controls before loading a level, and nothing would
bring them back after the screen closes; this copy skips both, so the main menu stays as it was.

The other Open Level buttons (Adventure...) keep the game's own graph.
"""
import struct

from igz_file import Igz, unpack_offsets

ORIGINAL = 'Octane_Button_Open_Level'
NAME = 'Octane_Bbport_Cont_Level'  # the original's length, as Quit's was
SOURCE = f'vsc/common/ui/octane_buttons/{ORIGINAL.lower()}.igz'
LEVEL = 'Octane/Octane_CnpContent0/Octane_CnpContent0'

# The native graph's nodes (the same offsets scripts/quit_confirmation.py checks).
CHEAT_TEST = 0x1d78        # igVscTestBoolNode reached by the button press: (cheats on, cheats off)
NATIVE_BRANCHES = (0xfb0, 0x1098)
LOAD_MAP = 0x17f8          # igVscCppActionNode: load the button's level (nothing after it)
RESTORE = 0x1bf8           # igVscCppActionNode: enable the controls again, then open the button's gate
NEXT = 0x28                # an action node's next node


def graph(blob):
    g = Igz(blob)
    objects = dict(g.objects())
    expected = {0x7b0: 'igVscCppCompoundNode', 0x1028: 'igVscCppActionNode',
                LOAD_MAP: 'igVscCppActionNode', 0x1b28: 'igVscEntryPointNode',
                CHEAT_TEST: 'igVscTestBoolNode'}
    if any(objects.get(at) != kind for at, kind in expected.items()):
        raise ValueError('unsupported native Open Level graph')
    if (g.u64(CHEAT_TEST + 0x18), g.u64(CHEAT_TEST + 0x20)) != NATIVE_BRANCHES:
        raise ValueError('unexpected native Open Level branches')
    # Both branches load the marker map: no cheat warning, no fade, no locked controls.
    g.set_u64(CHEAT_TEST + 0x18, LOAD_MAP)
    g.set_u64(CHEAT_TEST + 0x20, LOAD_MAP)
    # The press disables the menu's controls first (0x1d10); a level that loads takes the menu away, but the
    # marker map opens the Custom Content screen over it and the menu stays: after "load map" the controls
    # come back and the button's gate opens (what the native dialog's Back does), or the menu stays frozen.
    if objects.get(RESTORE) != 'igVscCppActionNode' or g.u64(LOAD_MAP + NEXT) != 0 or \
            g.u64(RESTORE + NEXT) != 0x1c58 or LOAD_MAP + NEXT in g.sites['ROFS']:
        raise ValueError('unexpected native Open Level control restoration')
    g.set_u64(LOAD_MAP + NEXT, RESTORE)
    g.add_site('ROFS', LOAD_MAP + NEXT)
    g.strings = [s.replace(ORIGINAL, NAME) for s in g.strings]
    # Renamed exports need matching hashes for the native graph metadata lookup.
    from graphics_tab import fnv1a
    for table, kind in g.objects():
        if kind == 'igNameList':
            start = g.u64(table + 32)
            for i in range(g.u32(table + 12)):
                entry = start + i * 16
                g.set_u32(entry + 8, fnv1a(g.string_at(entry)))
    return g.build()


def bind(g, behavior):
    """Only the Custom Content button's behavior uses the private graph."""
    f = g.fixup('EXNM')
    entries = list(struct.iter_unpack('<II', f[3][:f[1] * 8]))
    externals = [(a, b) for a, b in entries if not b & 0x80000000]
    meta = behavior + 0x20
    if (meta not in g.read_list('RNEX', unpack_offsets) or
            g.strings[externals[g.u64(meta)][0]] != ORIGINAL):
        raise ValueError('unexpected Custom Content behavior type')
    g.set_u64(meta, len(externals))
    entries.append((g.string_index(NAME), g.string_index(NAME)))
    f[1], f[3] = len(entries), b''.join(struct.pack('<II', *e) for e in entries)
    f[4] = (f[2] + len(f[3]) + 3) & ~3
    deps = g.fixup('TDEP')
    raw = deps[3].split(b'\0')[:deps[1] * 2]
    raw.extend((NAME.encode(), f'vsc:/common/UI/Octane_Buttons/{NAME}.igz'.encode()))
    deps[1] += 1
    deps[3] = b''.join(s + b'\0' for s in raw)
    deps[4] = (deps[2] + len(deps[3]) + 3) & ~3
