#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The game's Options menu "Graphics" tab: relabelled menu text in an extra archive, update3.pak.

The Options menu (ui/Octane_Options_Menu.igz) has a fifth tab, Language Select, that the game
hides in this region. The port shows it again and opens its own settings menu when it is chosen
(gpu/shim/bbport_graphics_tab.cpp); this script renames it "Graphics" in the menu's available USA/EU text
tables (ui/Octane_Options_Menu_*.lng).

The game loads archives/update.pak, update2.pak, ... until one is missing, each overriding the
files of the ones before; the 1.21 update's own menu files are in update.pak/update2.pak. The
newest copy of each text table is read from the player's own archives, relabelled, and written
to a small update3.pak (uncompressed, the archives' own format) that the game loads last.

Diagnostics: the Options menu files of every archive searched are copied to
OUT/graphics-tab/dump/<archive>/ (a few hundred kilobytes).

Prints "archives/update<N>.pak=<file>" (update3.pak, or the first free number after a mod's own
update archives) for run.py/run.sh, or nothing when the
graphics_tab setting is off or the files are not found.

usage: graphics_tab.py GAME --out OUT [--settings bbport.ini]
"""
import argparse
from contextlib import ExitStack
import hashlib
import lzma
import struct
import sys
import zlib
from pathlib import Path

from mod_components import long_path
import content_button

# Searched newest first: the first archive that has a file wins.
ARCHIVES = ('update2.pak', 'update.pak', 'juicedomain_permanent.pak',
            'juicedomain_onlinemenus.pak')
OUTPUT = 'archives/update3.pak'
# The tab's label is the string before this placeable name in each text table.
ANCHOR = b'Comp__Menu_ButtonWithIcon005_behaviors_0'
LABELS = {'en': 'Graphics', 'fr': 'Graphismes', 'mx': 'Gráficos', 'pt': 'Gráficos',
          'es': 'Gráficos', 'de': 'Grafik', 'it': 'Grafica', 'ar': 'ﺍﻟﺮﺳﻮﻣﻴﺎﺕ'}
DUMP = ('octane_options_menu', 'octane_options_languageselect', 'octane_mainmenu', 'octane_main_menu',
        'octane_startscreen_menu')
SECTOR = 0x800


def fnv1a(text):
    h = 0x811C9DC5
    for c in text.lower().encode('utf-8'):
        h = ((h ^ c) * 0x01000193) & 0xFFFFFFFF
    return h


class Archive:
    """An igArchive (IGA version 13) read in place: the header and tables, then file data."""

    def __init__(self, path):
        self.f = open(path, 'rb')
        head = self.f.read(0x38)
        (magic, version, _toc, count, sector, self.divider, self.slop, n_large, n_medium, n_small,
         name_off, name_size, self.flags) = struct.unpack('<IIIIIIIIIIQII', head)
        if magic != 0x1A414749 or version != 13 or sector != SECTOR:
            raise ValueError(f'{path.name}: unexpected archive header')
        tables = self.f.read(4 * count + 16 * count + 4 * n_large + 2 * n_medium + n_small)
        pos = 4 * count
        self.infos = [struct.unpack_from('<IiIi', tables, pos + 16 * i) for i in range(count)]
        pos += 16 * count
        self.large = struct.unpack_from(f'<{n_large}I', tables, pos); pos += 4 * n_large
        self.medium = struct.unpack_from(f'<{n_medium}H', tables, pos); pos += 2 * n_medium
        self.small = tables[pos:pos + n_small]
        self.f.seek(name_off)
        names = self.f.read(name_size)
        self.names = []
        for i in range(count):
            o = struct.unpack_from('<i', names, 4 * i)[0]
            end = names.index(b'\0', o)
            end2 = names.index(b'\0', end + 1)
            self.names.append((names[o:end].decode('utf-8', 'replace'),
                               names[end + 1:end2].decode('utf-8', 'replace')))

    def logical(self, i):
        full, logical = self.names[i]
        return (logical or full).replace('\\', '/')

    def read(self, i):
        offset, ordinal, size, block_index = self.infos[i]
        offset |= (ordinal & 0xFF) << 32  # archives past 4 GiB: the offset's high byte
        if block_index == -1:
            self.f.seek(offset)
            return self.f.read(size)
        comp = (block_index & 0xFFFFFFFF) >> 28
        first = block_index & 0x0FFFFFFF
        out = bytearray(size)
        for b in range((size + 0x7FFF) >> 15):
            bi = first + b
            if 0x7F * SECTOR < size:
                if 0x7FFF * SECTOR < size:
                    e, n, mask, bit = self.large[bi], self.large[bi + 1], 0x7FFFFFFF, 31
                else:
                    e, n, mask, bit = self.medium[bi], self.medium[bi + 1], 0x7FFF, 15
            else:
                e, n, mask, bit = self.small[bi], self.small[bi + 1], 0x7F, 7
            boff = (e & mask) * SECTOR
            bsize = (n & mask) * SECTOR - boff
            dsize = min(0x8000, size - b * 0x8000)
            self.f.seek(offset + boff)
            src = self.f.read(bsize)
            if not (e >> bit) & 1:
                chunk = src[:dsize]
            elif comp == 1:
                csize = struct.unpack_from('<H', src, 0)[0]
                chunk = zlib.decompress(src[2:2 + csize], -15)
            elif comp == 2:
                csize = struct.unpack_from('<I', src, 0)[0]
                alone = src[4:9] + struct.pack('<Q', dsize) + src[9:9 + csize]
                try:
                    chunk = lzma.LZMADecompressor(format=lzma.FORMAT_ALONE).decompress(alone, dsize)
                except lzma.LZMAError:
                    # a block ending in an end marker (some mod packers' archives, 01/12), refused
                    # with its size given: read with the size unknown, up to the marker (the game reads both)
                    alone = src[4:9] + struct.pack('<q', -1) + src[9:9 + csize]
                    chunk = lzma.LZMADecompressor(format=lzma.FORMAT_ALONE).decompress(alone, dsize)
            else:
                raise ValueError(f'compression {comp}')
            out[b * 0x8000:b * 0x8000 + dsize] = chunk[:dsize]
        return bytes(out)


def relabel(text, label):
    k = text.find(ANCHOR)
    if k < 0 or text.count(ANCHOR) != 1:
        raise ValueError('tab label not found')
    j = k - 1
    while text[j] == 0:
        j -= 1
    start = text.rfind(b'\0', 0, j) + 1
    # The new label takes the old one's bytes, padded with spaces: the string table is read one
    # NUL-terminated string after another, so extra NULs would be empty strings that shift every
    # later one (OCTR v0.7: the first tab, Gameplay, last in the table, showed "Crash Cove").
    # Its terminator and alignment padding stay as they were.
    return text[:start] + same_length(text[start:j + 1], label) + text[j + 1:]


def write_archive(dest, files, template):
    """files: [(full name, logical name, ordinal, data)], uncompressed (block index -1)."""
    files = sorted(files, key=lambda f: fnv1a(f[1]))
    count = len(files)
    names = bytearray(4 * count)
    for i, (full, logical, _ordinal, _data) in enumerate(files):
        struct.pack_into('<i', names, 4 * i, len(names))
        names += full.encode('utf-8') + b'\0' + logical.encode('utf-8') + b'\0' + b'\0' * 4
    toc_size = 4 * count + 16 * count
    data_start = (0x38 + toc_size + SECTOR - 1) // SECTOR * SECTOR
    infos = bytearray()
    body = bytearray()
    for full, logical, ordinal, data in files:
        infos += struct.pack('<IiIi', data_start + len(body), ordinal, len(data), -1)
        body += data + b'\0' * (-len(data) % SECTOR)
    name_off = data_start + len(body)
    # The lookup: an id's expected position is id // divider, searched within +-slop
    # (essentialui.pak, 4 files: divider 0x3fffffff).
    divider = (1 << 32) // count - 1
    slop = max(abs(i - fnv1a(f[1]) // divider) for i, f in enumerate(files)) + 1
    head = struct.pack('<IIIIIIIIIIQII', 0x1A414749, 13, toc_size, count, SECTOR, divider,
                       slop, 0, 0, 0, name_off, len(names), template.flags)
    toc = b''.join(struct.pack('<I', fnv1a(f[1])) for f in files) + infos
    out = bytearray(head + toc)
    out += b'\0' * (data_start - len(out))
    out += body + names
    tmp = dest.with_suffix('.tmp')
    tmp.write_bytes(out)
    tmp.replace(dest)


def rename(old, new):
    """A same-length rename of the one string `old` in a visual script."""
    assert len(old) == len(new)

    def patch(data):
        if data.count(old + b'\0') != 1:
            raise ValueError(f'{old.decode()} not found once')
        return data.replace(old + b'\0', new + b'\0')
    return patch


def show_tab(data):
    """ui/Octane_Options_Menu.igz (1.21 update): the fifth tab's placeable (the fifth child of the
    Buttons placeable) has alpha 0, and stays 0 in the NoExtraButton and NoExtraAndTutorialsButtons
    layouts; only the Switch layout (NXLayout) fades it in. Its alpha and those two keyframes
    become 1. Offsets are in the file's data section, each checked first."""
    data = bytearray(data)
    if data[:4] != b'\x01ZGI':
        raise ValueError('Octane_Options_Menu.igz: not an igz file')
    base = struct.unpack_from('<I', data, 0x28)[0]
    placeable, keyframes = 0x1370, (0x2a30, 0x2b98)
    one = struct.pack('<f', 1.0)
    if (data[base + placeable + 0xe0:base + placeable + 0xe4] != b'\0' * 4 or
            data[base + 0x1250 + 0xe0:base + 0x1250 + 0xe4] != one):
        raise ValueError('Octane_Options_Menu.igz: unexpected layout')
    data[base + placeable + 0xe0:base + placeable + 0xe4] = one
    for k in keyframes:
        if struct.unpack_from('<q', data, base + k + 0x10)[0] != -1 or data[base + k + 0x18:base + k + 0x1c] != b'\0' * 4:
            raise ValueError('Octane_Options_Menu.igz: unexpected keyframe')
        data[base + k + 0x18:base + k + 0x1c] = one
    return graphics_entry(bytes(data))


def graphics_entry(blob):
    """Keep Graphics between the last available option and Privacy in every native layout."""
    from igz_file import Igz, unpack_offsets
    g = Igz(blob)
    # The Vec3 track's metafield is a named external, not a local object pointer.
    g.sites['RNEX'] = g.read_list('RNEX', unpack_offsets)
    xy = lambda p: struct.unpack_from('<2f', g.data, p)
    step = tuple(b-a for a, b in zip(xy(0xd90+0x60), xy(0xc70+0x60)))
    if step != (12.0, 105.0) or g.types[g.u64(0x2870)] != 'igGuiVec3Track':
        raise ValueError('Options: unexpected button spacing/position track')

    def following(target, previous):
        struct.pack_into('<2f', g.data, target, *(a+b for a, b in zip(xy(previous), step)))

    following(0x1370+0x60, 0x1490+0x60)  # Full menu: after Extras.
    following(0x1250+0x60, 0x1370+0x60)  # Privacy must not occupy Graphics' slot.
    following(0x28d0+0x18, 0x21f0+0x18)  # NX: after Extras.
    following(0x3070+0x18, 0x28d0+0x18)
    following(0x2b10+0x18, 0x1cd8+0x18)  # No Extras: after Hints.
    following(0x3230+0x18, 0x2b10+0x18)

    # The in-race layout had only an alpha track for Language Select. Give it
    # a position track too, so native layout switching moves Graphics with Controls.
    start, end = 0x2870, 0x28f8  # Native Vec3 track, keyframe list and keyframe.
    cloned = g.append(g.data[start:end])
    for tag, sites in g.sites.items():
        for site in list(sites):
            if start <= site < end:
                target = cloned + site - start
                g.add_site(tag, target)
                if tag == 'ROFS':
                    value = g.u64(site)
                    if start <= value < end:
                        g.set_u64(target, cloned + value - start)
    key = cloned + 0x28d0 - start + 0x18
    following(key, 0x42b0+0x18)  # No Extras/Hints: after Controls.
    following(0x3150+0x18, key)
    tracks = g.u64(0x2978+0x18)
    if g.u32(tracks+0xc) != 1 or g.u64(g.u64(tracks+0x20)) != 0x29d0:
        raise ValueError('Options: unexpected in-race layout tracks')
    values = g.append(struct.pack('<QQ', 0x29d0, cloned))
    g.add_site('ROFS', values)
    g.add_site('ROFS', values+8)
    g.set_u32(tracks+0xc, 2)
    g.set_u32(tracks+0x10, 2)
    g.set_u32(tracks+0x18, 16)
    g.set_u64(tracks+0x20, values)
    return g.build()


def graphics_page(blob):
    from igz_file import Igz
    from widescreen_startup import IGZ
    g = Igz(blob)
    roots = [o for o in IGZ(blob).objects if o.get("name") == "Sprite_blank_tga"]
    if len(roots) != 1:
        raise ValueError("unexpected Graphics backdrop")
    from graphics_widgets import add_widgets
    add_widgets(g)
    root = roots[0]["ptr"]
    struct.pack_into("<f", g.data, root+0xe0, 0.0)
    g.set_u32(root+12, g.u32(root+12) | 0x400)
    return g.build()


# Files changed in update3.pak: logical name -> change.
CHANGES = {f'ui/octane_options_menu_{lang}.lng': (lambda label: lambda data: relabel(data, label))(label)
           for lang, label in LABELS.items()}
CHANGES['ui/octane_options_menu.igz'] = show_tab
# The Options menu's root script hides the fifth tab in this region by name: the name is changed
# to one that matches nothing, so the hide does nothing.
CHANGES['vsc/ui/octane_options_menu/octane_options_menu_root.igz'] = rename(
    b'Comp__Menu_ButtonWithIcon005', b'Comp__Menu_ButtonWithIcon00X')
CHANGES['ui/octane_options_languageselect.igz'] = graphics_page


# ---- The main menu's Custom Content button (Create and Play) ----------------------------------
# The main menu (ui/Octane_MainMenu.igz, 1.21 update) has a seventh button, Wireless
# (Comp__Menu_ButtonWithIcon), shown only in the Switch layout. It becomes Custom Content, right below
# Pit Stop: relabelled, shown, reachable from its neighbours (Highscores and Wumpa Challenges move down
# one row), with a plus icon, Pit Stop's picture on the right, and its "open level" names a map that does
# not exist, Octane/Octane_CnpContent0, which the port's loadMap2_VSC hook turns into opening the Custom
# Content screen (gpu/shim/bbport_graphics_tab.cpp). Its press runs a private copy of the Open Level graph
# that loads at once (scripts/content_button.py): no fade, no locked controls.
# (Until Create and Play this slot was the port's Quit Game button: Quit is in the Insert / L3+R3 menu and
# at the bottom of the Custom Content screen.)
CONTENT_KEY = 'Comp__Menu_ButtonWithIcon_behaviors_0'
CONTENT_LABELS = {
    'en': ('Custom Content', 'Install and play characters, tracks and kart pieces made by the community.'),
    'fr': ('Contenu perso', 'Installez et jouez aux personnages, circuits et pièces de kart de la communauté.'),
    'mx': ('Contenido extra', 'Instala y juega personajes, pistas y piezas de kart hechos por la comunidad.'),
    'es': ('Contenido extra', 'Instala y juega personajes, circuitos y piezas de kart hechos por la comunidad.'),
    'pt': ('Conteúdo extra', 'Instale e jogue personagens, pistas e peças de kart feitos pela comunidade.'),
    'de': ('Eigene Inhalte', 'Fahrer, Strecken und Kartteile der Community installieren und spielen.'),
    'it': ('Contenuti extra', 'Installa e gioca personaggi, piste e pezzi di kart creati dalla community.'),
    'ar': ('Custom Content', 'Install and play characters, tracks and kart pieces made by the community.'),
}
# The plus icon (scripts/assets/cnp_plus_icon.png): a texture of the port's own, in update3.pak, named
# the way the game's own icon textures are. The button draws the material its navigation item names
# (+0x158: octane_ui_ico_wireless in juice_Octane_MainMenu_materials, the plug); that material's texture
# becomes the plus (materials_with_icon). The menu's own CGuiMaterial naming octane_ui_ico_adventure.tga
# by path draws nothing on the buttons and stays as it is.
CONTENT_ICON_PNG = Path(__file__).resolve().parent / 'assets' / 'cnp_plus_icon.png'
CONTENT_ICON_FILE = 'textures/GuiStandard_diffuse,textures@!ui!Octane!Icons!octane_ui_ico_cnpplus`tga,101.igz'
CONTENT_ICON_NAME = 'data/Octane/textures/ui/Octane/Icons/octane_ui_ico_cnpplus.tga'
WIRELESS_ICON_MATERIAL = 'octane_ui_ico_wireless'
WIRELESS_ICON_TEXTURE = 'GuiStandard_diffuse,textures@!ui!Octane!Icons!octane_ui_raceselect_ico_wireless`tga,101'
# bbport.ini cnp_menu_button: on (the default), noicon (the button with Wireless's own plug icon, no plus
# texture) or off (the game's own main menu): a way to tell which part of the button a game does not take.
CONTENT_MODES = ('on', 'noicon', 'off')
CONTENT_MODE = 'on'


def same_length(old, new):
    """`new` in `old`'s place: padded with spaces (the string table keeps its layout)."""
    new = new.encode('utf-8')
    if len(new) > len(old):
        raise ValueError(f'{new!r} longer than {old!r}')
    return new + b' ' * (len(old) - len(new))


def content_labels(label, hint):
    """ui/Octane_MainMenu_<lang>.lng: Wireless's label and hint (the strings after and before its key in the
    table). The game takes a text table only with its string table the size it was (as relabel and the Quit
    labels keep it): the three strings hint, key and label are written again in the same bytes, the hint
    padded with spaces, so "Custom Content" fits where "Wireless" was and nothing after them moves."""
    def patch(data):
        k = data.find(CONTENT_KEY.encode() + b'\0')
        if k < 0 or data.count(CONTENT_KEY.encode() + b'\0') != 1:
            raise ValueError('Wireless label not found')
        key = CONTENT_KEY.encode()
        l_start = k + len(key) + 1
        l_end = data.index(b'\0', l_start)
        room = l_end
        while data[room] == 0:
            room += 1
        h_end = k
        while data[h_end - 1] == 0:
            h_end -= 1
        h_start = data.rfind(b'\0', 0, h_end) + 1
        if h_start % 2 or k % 2 or l_start % 2 or room % 2:
            raise ValueError('unexpected string alignment')
        label_part = label.encode('utf-8') + b'\0'
        label_part += b'\0' * (len(label_part) % 2)
        key_part = key + b'\0' + b'\0' * ((len(key) + 1) % 2)
        hint_room = (room - h_start) - len(key_part) - len(label_part)
        text = hint.encode('utf-8')
        if hint_room < len(text) + 1 or hint_room % 2:
            raise ValueError(f'{label!r} and its hint do not fit')
        hint_part = text + b' ' * (hint_room - 1 - len(text)) + b'\0'
        region = hint_part + key_part + label_part
        assert len(region) == room - h_start
        out = data[:h_start] + region + data[room:]
        sys.path.insert(0, str(Path(__file__).resolve().parent))
        from igz_file import Igz
        before, after = Igz(data), Igz(out)
        i = before.strings.index(CONTENT_KEY)
        if (len(after.strings) != len(before.strings) or after.strings[i] != CONTENT_KEY or
                after.strings[i + 1] != label or after.strings[i - 1].rstrip() != hint or
                [s for j, s in enumerate(after.strings) if j not in (i - 1, i + 1)] !=
                [s for j, s in enumerate(before.strings) if j not in (i - 1, i + 1)]):
            raise ValueError('text table not rewritten in place')
        return out
    return patch


def show_content(data):
    """ui/Octane_MainMenu.igz: Wireless (shown only on the Switch) becomes visible, sits right below Pit
    Stop, and Highscores and Wumpa Challenges move one row down; its level, icon and picture change.
    Offsets in the file's data section, each checked first."""
    data = bytearray(data)
    if data[:4] != b'\x01ZGI':
        raise ValueError('Octane_MainMenu.igz: not an igz file')
    base = struct.unpack_from('<I', data, 0x28)[0]
    wireless, pitstop, highscores, wumpa, online = 0x41d0, 0x40b0, 0x3f90, 0x3cf0, 0x42f0  # placeables
    # Navigation items (up +0x110, down +0x118): Pit Stop -> Custom Content -> Highscores.
    links = {0x5fb0 + 0x118: (highscores, wireless),     # Pit Stop's down
             0x5988 + 0x110: (online, pitstop),           # Custom Content's up
             0x5988 + 0x118: (pitstop, highscores),       # Custom Content's down
             0x6730 + 0x110: (pitstop, wireless)}         # Highscores' up
    for at, (old, _new) in links.items():
        if struct.unpack_from('<Q', data, base + at)[0] != old:
            raise ValueError('Octane_MainMenu.igz: unexpected navigation')
    for at, (_old, new) in links.items():
        struct.pack_into('<Q', data, base + at, new)
    # Rows are 105 apart on the menu's slant (12 to the right each): Pit Stop (6, 52.5), Custom Content
    # (18, 157.5), Highscores (30, 262.5), Wumpa Challenges (42, 367.5).
    rows = {wireless: ((12.0, 105.0), (18.0, 157.5)), highscores: ((18.0, 157.5), (30.0, 262.5)),
            wumpa: ((30.0, 262.5), (42.0, 367.5))}
    for placeable, (old, _new) in rows.items():
        if struct.unpack_from('<2f', data, base + placeable + 0x60) != old:
            raise ValueError('Octane_MainMenu.igz: unexpected button position')
    for placeable, (_old, new) in rows.items():
        struct.pack_into('<2f', data, base + placeable + 0x60, *new)
    # Highscores' layout without Pit Stop (NoPitstopLayout keyframe) keeps it below Custom Content too.
    key = 0x6c88 + 0x18
    if struct.unpack_from('<3f', data, base + key) != (18.0, 157.5, 0.0):
        raise ValueError('Octane_MainMenu.igz: unexpected Highscores keyframe')
    struct.pack_into('<3f', data, base + key, 30.0, 262.5, 0.0)
    # Its alpha is 0 (only the Switch layout fades it in), as the Graphics tab's was: now 1.
    if data[base + wireless + 0xe0:base + wireless + 0xe4] != b'\0' * 4:
        raise ValueError('Octane_MainMenu.igz: unexpected Wireless alpha')
    data[base + wireless + 0xe0:base + wireless + 0xe4] = struct.pack('<f', 1.0)
    # Its standard-layout animation keeps it at alpha 0 (keyframe type 0xd, value 0): now 1.
    key = 0x5dc8
    if (struct.unpack_from('<qqq', data, base + key) != (0xd, 1, -1) or
            data[base + key + 0x18:base + key + 0x1c] != b'\0' * 4):
        raise ValueError('Octane_MainMenu.igz: unexpected Wireless keyframe')
    data[base + key + 0x18:base + key + 0x1c] = struct.pack('<f', 1.0)
    # The picture on the right while it is selected: Pit Stop's (Wireless's is the Switch's).
    picture = 0x5988 + 0x198
    if struct.unpack_from('<Q', data, base + picture)[0] != 0x3750:
        raise ValueError('Octane_MainMenu.igz: unexpected Wireless picture')
    struct.pack_into('<Q', data, base + picture, 0x33f0)
    return own_content_level(bytes(data), wireless)


def own_content_level(blob, wireless):
    """Only the Wireless button's level becomes the Custom Content marker (as OCTR v0.7.1 did for Quit).

    The file keeps each string once: the Online button's script behavior and Wireless's both hold
    the index of the one "Octane/Octane_OnlineLobby/Octane_OnlineLobby". A new string is added to the
    table and only Wireless's behavior (the igGuiVscBehavior in the placeable's behavior list) points
    to it; Online's still names its lobby. The icon is the materials file's (materials_with_icon)."""
    import bisect
    sys.path.insert(0, str(Path(__file__).resolve().parent))  # scripts/ (also with python -I)
    from igz_file import Igz
    igz = Igz(blob)
    online = 'Octane/Octane_OnlineLobby/Octane_OnlineLobby'
    if igz.strings.count(online) != 1:
        raise ValueError('Octane_MainMenu.igz: online lobby level not found')
    k = igz.strings.index(online)
    objects = igz.objects()
    starts = [o for o, _ in objects]

    def owner(off):
        return objects[bisect.bisect_right(starts, off) - 1]

    def referrers(target):
        return [s for s in igz.sites['ROFS'] if igz.u64(s) & 0x0FFFFFFFFFFFFFFF == target]

    mine, others = [], 0
    for site in igz.sites['RSTT']:
        if igz.u64(site) != k:
            continue
        behavior, kind = owner(site)
        lists = [owner(s)[0] for s in referrers(behavior) if owner(s)[1] == 'igGuiBehaviorList']
        placeables = {owner(s)[0] for lst in lists for s in referrers(lst)
                      if owner(s)[1] == 'igGuiPlaceable'}
        if kind == 'igGuiVscBehavior' and placeables == {wireless}:
            mine.append(site)
        else:
            others += 1
    if len(mine) != 1 or others < 1:
        raise ValueError(f'Octane_MainMenu.igz: Wireless level references {len(mine)}, others {others}')
    igz.set_u64(mine[0], igz.string_index(content_button.LEVEL))
    content_button.bind(igz, owner(mine[0])[0])
    out = igz.build()
    check = Igz(out)
    if (check.strings[check.u64(mine[0])] != content_button.LEVEL or
            sum(check.u64(s) == k for s in check.sites['RSTT']) != others):
        raise ValueError('Octane_MainMenu.igz: Wireless level not separated')
    return out


# The menu's icon textures are dependencies of its materials file (juice_Octane_MainMenu_materials.igz lists
# octane_ui_ico_adventure`tga,101 and the others), which the menu loads first. As for the lobby's Hall of Fame
# icon (scripts/ranked_ui_assets.py clone_hof_icon_material), the plus texture is listed there and the
# Wireless icon material's texture handle names it ("image" in that texture's file) in place of the plug.
# Nothing in the menu itself changes for the icon: a texture among the menu's own dependencies, or the
# menu's CGuiMaterial naming a texture by path, kept the menu from opening (04/12).
ICON_MATERIALS = 'ui/materialinstances/juice_octane_mainmenu_materials.igz'


def materials_with_icon(blob):
    sys.path.insert(0, str(Path(__file__).resolve().parent))
    from igz_file import Igz, unpack_offsets
    g = Igz(blob)
    name = CONTENT_ICON_FILE.removeprefix('textures/').removesuffix('.igz')
    deps = g.fixup('TDEP')
    raw = deps[3].split(b'\0')[:deps[1] * 2]
    if not any(b'octane_ui_ico_adventure' in r for r in raw[0::2]):
        raise ValueError('juice_Octane_MainMenu_materials.igz: unexpected dependencies')
    # The Wireless icon material: igGraphicsMaterial -> +0x58 attribute list -> its first attribute, the
    # igGraphicsTexture whose +0x28 handle names the plug texture's "image".
    kinds = dict(g.objects())
    name_list = next(off for off, kind in kinds.items() if kind == 'igNameList')
    obj_list = next(off for off, kind in kinds.items() if kind == 'igObjectList')
    count = g.u32(name_list + 0x0c)
    names = {g.strings[g.u32(g.u64(name_list + 0x20) + i * 16)]: g.u64(g.u64(obj_list + 0x20) + i * 8)
             for i in range(count)}
    material = names.get(WIRELESS_ICON_MATERIAL)
    if material is None or kinds.get(material) != 'igGraphicsMaterial':
        raise ValueError(f'juice_Octane_MainMenu_materials.igz: no {WIRELESS_ICON_MATERIAL}')
    texture = g.u64(g.u64(g.u64(material + 0x58) + 0x20))
    handle = texture + 0x28
    handles = g.fixup('EXNM')
    entries = [struct.unpack_from('<II', handles[3], i * 8) for i in range(handles[1])]
    value = g.u32(handle)
    if (kinds.get(texture) != 'igGraphicsTexture' or handle not in g.read_list('RHND', unpack_offsets) or
            not value & 0x80000000 or (value & 0x7fffffff) >= len(entries) or
            [g.strings[part & 0x7fffffff] for part in entries[value & 0x7fffffff]] !=
            ['image', WIRELESS_ICON_TEXTURE]):
        raise ValueError(f'juice_Octane_MainMenu_materials.igz: unexpected {WIRELESS_ICON_MATERIAL} texture')
    if name.encode() not in raw[0::2]:
        raw.extend((name.encode(), ('textures:/' + name + '.igz').encode()))
        deps[1] += 1
        deps[3] = b''.join(s + b'\0' for s in raw)
        deps[4] = (deps[2] + len(deps[3]) + 3) & ~3
    g.set_u32(handle, 0x80000000 | handles[1])
    handles[3] = handles[3][:handles[1] * 8] + struct.pack(
        '<II', g.string_index('image'), g.string_index(name) | 0x80000000)
    handles[1] += 1
    handles[4] = (handles[2] + len(handles[3]) + 3) & ~3
    return g.build()


def content_icon():
    """The plus icon's texture file, made like the port's other icons (scripts/ui_texture.py)."""
    from ui_texture import ASSETS, texture_igz
    return texture_igz((ASSETS / 'texture_template.igz').read_bytes(), CONTENT_ICON_PNG,
                       '[octane_ui_ico_cnpplus.tga]', texture_name=CONTENT_ICON_NAME)


# Optional: built when found (an older game without the 1.21 menu keeps the rest).
OPTIONAL = {f'ui/octane_mainmenu_{lang}.lng': content_labels(*labels)
            for lang, labels in CONTENT_LABELS.items()}
OPTIONAL['ui/octane_mainmenu.igz'] = show_content
OPTIONAL[content_button.SOURCE] = content_button.graph
# The main menu's root script handles Wireless by name (hidden off the Switch): the name matches
# nothing now, as with the Graphics tab.
OPTIONAL['vsc/ui/octane_mainmenu/octane_mainmenu_root.igz'] = rename(
    b'Comp__Menu_ButtonWithIcon', b'Comp__Menu_ButtonWithIcoX')


# The Ready material also references this texture, normally loaded only in online
# menus/races. Graphics must be able to open from any frontend screen.
WIDGET_RESOURCES = {
    'textures/guistandard_diffuse,textures@!ui!octane!icons!octane_ui_ico_singlerace`tga,101.igz',
}

def search_archives(game):
    """The archives searched for each file, newest first: a mod's own update3.pak... (its track lists,
    its menus), then the game's."""
    from mod_file_paths import extra_updates
    return list(reversed(extra_updates(game))) + list(ARCHIVES)


def slot(game):
    """The port's update archive's name: update3.pak, or the first number after a mod's own (25/11: a mod
    with an update3.pak turned off the Graphics tab and with it the new tracks)."""
    from mod_file_paths import extra_updates
    return f'update{3 + len(extra_updates(game))}.pak'


def build(game, dest, dump, *, asset_transform=None, tracks=None, menus=True):
    # Compose layout corrections before adding widgets: the generated update3 archive
    # loads after the native archives and would otherwise hide their layout changes.
    def source(archive, index, name, logical):
        data = archive.read(index)
        return asset_transform(name, logical, data) if asset_transform else data

    if tracks is None:
        # Every build carries the new tracks (scripts/track_content.py), also the ones rebuilt with
        # other menus (Pack Tacho's, widescreen.py's): without them the tracks were gone.
        try:
            import track_content
            tracks = track_content.entries(game)
        except (OSError, ValueError, KeyError, StopIteration, struct.error, ImportError) as error:
            print(f'Tracks: not added ({error})')
            tracks = []
    from mod_file_paths import resolve
    with ExitStack() as stack:
        found = {}  # logical name (lower case) -> (archive, index, archive name)
        archives = []
        for name in search_archives(game):
            path = resolve(game / 'archives' / name)
            if not path.is_file():
                continue
            archive = Archive(path)
            stack.callback(archive.f.close)
            archives.append(archive)
            for i in range(len(archive.names)):
                logical = archive.logical(i)
                low = logical.lower()
                if any(d in low for d in DUMP):
                    # Diagnostics only: in the extended-length form (a deep game folder passes
                    # Windows' 260 characters here: v0.8.4 turned the Graphics tab off for it),
                    # and a copy that still cannot be written turns nothing off.
                    try:
                        target = long_path(dump / name / logical)
                        target.parent.mkdir(parents=True, exist_ok=True)
                        target.write_bytes(archive.read(i))
                    except OSError as error:
                        print(f'Graphics tab: diagnostic copy of {logical} not written ({error})')
                if (low in CHANGES or low in OPTIONAL or low in WIDGET_RESOURCES or low == ICON_MATERIALS) and \
                        low not in found:
                    found[low] = (archive, i, name)
        files = []
        # graphics_tab=0: no menu of the Options tab or Quit (the engine leaves them alone, so the game's own
        # menus stay), only the new tracks and the game fixes, which every player needs (29/11: with the setting
        # off the archive was not served and Neo Bowser City was missing).
        if menus:
            # Each edition ships a different language set; the graph/scripts and English are required.
            required = {name for name in CHANGES if not name.endswith('.lng')} | WIDGET_RESOURCES
            required.add('ui/octane_options_menu_en.lng')
            if not required <= set(found):
                missing = ', '.join(sorted(required - set(found)))
                raise ValueError(f'not found: {missing}')
            files = []
            for low in sorted((set(CHANGES) | WIDGET_RESOURCES) & set(found)):
                archive, i, name = found[low]
                full, logical = archive.names[i]
                data = source(archive, i, name, low)
                files.append((full, logical, archive.infos[i][1] & ~0xFF, (CHANGES[low](data) if low in CHANGES else data)))
                print(f'Graphics tab: {logical} from {name}')
            # Custom Content is all-or-nothing for the languages present in this edition, after the Graphics
            # files: the button's menu, texts, private graph and plus icon.
            content_required = {name for name in OPTIONAL if not name.endswith('.lng')}
            content_required.update(f'ui/octane_mainmenu_{lang}.lng' for lang in LABELS
                                    if f'ui/octane_options_menu_{lang}.lng' in found)
            if CONTENT_MODE == 'off':
                print('Graphics tab: no Custom Content button (cnp_menu_button=off): the game\'s own main menu')
            elif content_required <= set(found):
                try:
                    content_files = []
                    for low in sorted(content_required):
                        archive, i, name = found[low]
                        full, logical = archive.names[i]
                        if low == content_button.SOURCE:
                            full = full.replace(content_button.ORIGINAL, content_button.NAME)
                            logical = logical.replace(content_button.ORIGINAL, content_button.NAME)
                        content_files.append((full, logical, archive.infos[i][1] & ~0xFF,
                                              OPTIONAL[low](source(archive, i, name, low))))
                    if CONTENT_MODE == 'on' and ICON_MATERIALS in found:
                        archive, i, name = found[ICON_MATERIALS]
                        full, logical = archive.names[i]
                        content_files.append((full, logical, archive.infos[i][1] & ~0xFF,
                                              materials_with_icon(source(archive, i, name, ICON_MATERIALS))))
                        content_files.append((CONTENT_ICON_FILE, CONTENT_ICON_FILE, 0, content_icon()))
                    files += content_files
                    print('Graphics tab: Custom Content button in the main menu' +
                          (' with the plus icon' if CONTENT_MODE == 'on' and ICON_MATERIALS in found else
                           ' (Wireless\'s own icon: cnp_menu_button=noicon)' if CONTENT_MODE == 'noicon' else
                           ' (Wireless\'s own icon: the menu\'s materials file was not found)'))
                except (ValueError, KeyError, IndexError, struct.error, ImportError, OSError) as error:
                    print(f'Graphics tab: no Custom Content button ({type(error).__name__}: {error})')
            else:
                print('Graphics tab: no Custom Content button (not found: ' +
                      ', '.join(sorted(content_required - set(found))) + ')')
        # The port's new tracks (scripts/track_content.py): the track lists with them, their files.
        if tracks:
            taken = {f[1].lower() for f in files}
            for full, logical, data in tracks:
                if logical.lower() in taken:
                    raise ValueError(f'tracks: {logical} is a Graphics tab file too')
                files.append((full, logical, 0, data))
            print(f'Graphics tab: {len(tracks)} files of the new tracks')
        # Fixes to the game's own levels (scripts/game_fixes.py): in this archive, the last one the game
        # loads, so every player has them whatever mods are on.
        try:
            import game_fixes
            fixes = game_fixes.entries(game)
        except (OSError, ValueError, KeyError, struct.error, ImportError) as error:
            print(f'Game fixes: none ({error})')
            fixes = []
        taken = {f[1].lower() for f in files}
        files += [(full, logical, 0, data) for full, logical, data in fixes if logical.lower() not in taken]
        dest.parent.mkdir(parents=True, exist_ok=True)
        write_archive(dest, files, archives[0])


def enabled(settings):
    if not settings or not Path(settings).is_file():
        return True
    for line in Path(settings).read_text(encoding='utf-8', errors='replace').splitlines():
        key, _, value = line.partition('=')
        if key.strip() == 'graphics_tab':
            return value.strip() != '0'
    return True


def setting(settings, name, default=''):
    """A bbport.ini value (the last one wins, as the game reads it)."""
    value = default
    if settings and Path(settings).is_file():
        for line in Path(settings).read_text(encoding='utf-8', errors='replace').splitlines():
            key, sep, v = line.partition('=')
            if sep and key.strip() == name:
                value = v.strip()
    return value


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('game', type=Path)
    parser.add_argument('--out', required=True, type=Path)
    parser.add_argument('--settings', type=Path)
    args = parser.parse_args()
    import track_content
    # The port's tracks are part of the game (track_content.sync makes them mandatory): their lists are in
    # this archive, so it is made with graphics_tab=0 too, and without them nothing is made (the launch
    # stops: run.py, run.sh). 26/11: a player entered online without Neo Bowser City.
    required = bool(track_content.packages())
    if not enabled(args.settings) and not required:
        return
    from mod_file_paths import resolve
    archive_paths = [(a, resolve(args.game / 'archives' / a)) for a in search_archives(args.game)]
    stamp = hashlib.sha256(repr([
        (a, str(p.resolve()), p.stat().st_size, p.stat().st_mtime_ns, p.stat().st_ctime_ns)
        for a, p in archive_paths if p.is_file()]).encode()).hexdigest()[:16]
    output = 'archives/' + slot(args.game)
    if output != OUTPUT:
        print(f"Graphics tab: a mod has its own update archives; the port's goes after them ({output})")
    folder = args.out / 'graphics-tab'
    scripts = Path(__file__).resolve().parent
    digest = hashlib.sha256(b''.join((scripts / name).read_bytes() for name in
        ('graphics_tab.py', 'graphics_widgets.py', 'igz_file.py', 'content_button.py', 'ui_texture.py',
         'game_fixes.py', 'assets/cnp_plus_icon.png'))
        + track_content.digest().encode()).hexdigest()[:16]
    menus = enabled(args.settings)
    global CONTENT_MODE
    CONTENT_MODE = setting(args.settings, 'cnp_menu_button', 'on').lower()
    if CONTENT_MODE not in CONTENT_MODES:
        CONTENT_MODE = 'on'
    digest += '' if CONTENT_MODE == 'on' else '-cnp' + CONTENT_MODE
    dest = folder / f'update3-{digest}-{stamp}{"" if menus else "-tracks"}.pak'
    try:
        if not dest.is_file():
            try:
                tracks = track_content.entries(args.game)
            except (OSError, ValueError, KeyError, StopIteration, struct.error) as error:
                print(f'Tracks: not added ({error})')
                if required:
                    sys.exit(3)
                tracks = []
            try:
                build(args.game, dest, folder / 'dump', tracks=tracks, menus=menus)
            except (struct.error, ValueError, IndexError, KeyError) as error:
                # An Options menu that is not the one the tab is made for (another edition or dump of the game,
                # 02/12: "pack_into requires a buffer of at least 23918 bytes ... 23890"): the game started with
                # neither the tab nor the new tracks, which share this archive. The tracks and fixes without the tab.
                if not menus:
                    raise
                print(f"Graphics tab: this game's Options menu is not the expected one ({error}); "
                      'the tab is left out, the new tracks and game fixes are added')
                menus = False
                dest = folder / f'update3-{digest}-{stamp}-tracks.pak'
                if not dest.is_file():
                    build(args.game, dest, folder / 'dump', tracks=tracks, menus=False)
        from cache_cleanup import discard_files
        discard_files(folder, [old for old in folder.glob('update3-*.pak') if old != dest])
    except (OSError, ValueError, lzma.LZMAError, zlib.error) as error:
        print(f'Graphics tab: {error}, off')
        if required:
            sys.exit(3)
        return
    print(f'Graphics tab: Options menu tab relabelled ({dest.name})' if menus else
          f'Graphics tab: off; the new tracks and game fixes only ({dest.name})')
    print(f'{output}={dest}')


if __name__ == '__main__':
    main()
