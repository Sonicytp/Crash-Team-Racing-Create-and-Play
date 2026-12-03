#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Create and Play: what each mod in the mods folder is, for the Upload Content menu and the hub.

Every input the mod loader accepts (scripts/mod_library.py) is looked at read-only: a folder, a
.zip, a loose .pak or a standalone .xml patch. Nothing is extracted into mods/ or mod-state/; a PAK
inside a ZIP is copied to a temporary file only to read its index.

A mod gets one category (the label on its card) and any number of tags:

  character   adds a racer: ships archives/driver<name>.pak for a racer the game does not have
              (with the registration every racer mod carries: looseData/systemData.igz,
              characterlisting.igz)
  skin        a new or replaced outfit/skin of a racer the game has (driver<stock>_outfit_*.pak,
              outfits/, actors_stripped/Drivers/, the racers' textures)
  track       a new race track (track.json package, or a level archive t<NNN>_/a<NNN>_ that is not
              one of the game's)
  kart        kart pieces: body (kart<name>.pak), wheels (kartcustomization_wheels_*.pak), decals
              (*_decals.pak), paint (colorschemes, Vehicles/ColorSchemes), stickers
  hud         HUD and menus (ui/, vsc/ui/, GuiStandard textures)
  audio       music, voices and sounds only
  patch       executable patches only (a standalone shadPS4 XML, or a package that is only patches)
  other       anything else

Order of precedence for the category: track > character > kart > skin > hud > audio > patch > other.
A package that also carries executable patches keeps its asset category and gets the "code" tag.

"lobby_safe" marks content that other players may download automatically when they meet it in an
online lobby (the VRChat-style cache, scripts/cnp_cache.py): visual content only (character, skin,
kart) with no executable patches and no track. Everything else is only ever installed by the player.

usage: cnp_classify.py MODS_DIR [--game GAME_DIR] [--json]
"""
import argparse
import json
import re
import shutil
import sys
import tempfile
import zipfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

CATEGORIES = {
    'character': 'Character',
    'skin': 'Skin',
    'track': 'Track',
    'kart': 'Kart Piece',
    'hud': 'HUD & Menus',
    'audio': 'Audio',
    'patch': 'Code Patch',
    'other': 'Other',
}
PRECEDENCE = ('track', 'character', 'kart', 'skin', 'hud', 'audio', 'patch', 'other')
KART_PARTS = {'body': 'Kart Body', 'wheels': 'Wheels', 'decal': 'Decal', 'paint': 'Paint', 'sticker': 'Sticker'}
LOBBY_SAFE = {'character', 'skin', 'kart'}

# The base game's racers (archives/driver<name>.pak of CUSA13795 1.21). The game folder, when given,
# adds every driver archive it has; BB_KNOWN_HEROES (the character listing) adds the rest.
STOCK_RACERS = {
    'coco', 'cortex', 'crash', 'crunch', 'dingodile', 'fakecrash', 'komodojoe', 'ngin', 'nitrosoxide',
    'nitrousoxide', 'ntropy', 'papupapu', 'pentapenguin', 'pinstripe', 'polar', 'pura', 'ripperroo',
    'tinytiger', 'zam', 'zem',
}
# The base game's race and battle levels (t<NNN>_*, a<NNN>_*): the number is enough.
STOCK_LEVELS = {
    111, 112, 113, 114, 121, 122, 131, 132, 133, 134, 141, 142, 143, 144, 151, 152, 153, 154,
    211, 212, 213, 221, 222, 223, 231, 232, 233, 241, 242, 243, 255,
    115, 135, 145, 155, 191, 192, 193, 214, 224, 234, 244, 254,
}

DRIVER = re.compile(r'driver([a-z0-9]+)\.pak\Z')
DRIVER_PART = re.compile(r'driver([a-z0-9]+?)_(outfit|skin)_.*\.pak\Z')
LEVEL = re.compile(r'([ta])(\d{3})_([a-z0-9_]+?)(_flyby.*|_newflyby.*|_.*_outro)?\.pak\Z')
WHEELS = re.compile(r'kartcustomization_wheels_.*\.pak\Z')
DECALS = re.compile(r'kart.*_decals\.pak\Z')
KART = re.compile(r'kart(?!customization|uiicon)[a-z0-9_]*\.pak\Z')
UPDATE = re.compile(r'update\d*\.pak\Z')
ASSET_SUFFIXES = {'.pak', '.igz', '.lng', '.bk2', '.bnk', '.wem'}
README_SUFFIXES = {'.txt', '.md', '.png', '.jpg', '.jpeg', '.gif', '.webp', '.url', '.ini', '.json'}
MAX_PAK_FROM_ZIP = 256 * 1024 ** 2   # bigger ones (levels) are told apart by their names
SKIP = {'mod-state', '.cnp', '__macosx'}


def label(category):
    return CATEGORIES.get(category, 'Other')


def stock_racers(game=None, known_heroes=''):
    """The racers the game has (lower case, without "driver")."""
    racers = set(STOCK_RACERS)
    for name in (known_heroes or '').split(','):
        name = name.strip().lower()
        if name.startswith('driver') and len(name) > 6:
            racers.add(name[6:])
    if game:
        archives = Path(game) / 'archives'
        if archives.is_dir():
            for pak in archives.iterdir():
                m = DRIVER.match(pak.name.lower())
                if m:
                    racers.add(m.group(1))
    return racers


def stock_archives(game=None):
    """Names (lower case) of the archives the game itself has, when the game folder is given."""
    if not game:
        return set()
    archives = Path(game) / 'archives'
    try:
        return {p.name.lower() for p in archives.iterdir() if p.is_file()}
    except OSError:
        return set()


def pak_entries(path):
    """Logical paths (lower case) inside a game archive; [] when it cannot be read."""
    try:
        from archive_reader import Archive
        archive = Archive(path)
    except (OSError, ValueError, ImportError):
        return []
    try:
        return [f['path'].replace('\\', '/').lower() for f in archive.files]
    finally:
        try:
            archive.data.close()
            archive._file.close()
        except (AttributeError, OSError, ValueError):
            pass


class Listing:
    """The files of one mod input: [(relative path, size)], with a way to read a PAK's index."""

    def __init__(self, source):
        self.source = Path(source)
        self.files = []
        self._zip = None
        self._temp = None
        if self.source.is_dir():
            for path in sorted(self.source.rglob('*')):
                if path.is_symlink():
                    raise ValueError('linked files are not supported')
                if path.is_file():
                    self.files.append((path.relative_to(self.source).as_posix(), path.stat().st_size))
        elif self.source.suffix.lower() == '.zip':
            self._zip = zipfile.ZipFile(self.source)
            for info in self._zip.infolist():
                name = info.filename.replace('\\', '/')
                if info.is_dir() or name.startswith('/') or '..' in name.split('/'):
                    continue
                self.files.append((name, info.file_size))
        else:
            self.files.append((self.source.name, self.source.stat().st_size))

    def close(self):
        if self._zip:
            self._zip.close()
        if self._temp:
            shutil.rmtree(self._temp, ignore_errors=True)

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.close()

    def read_text(self, relative, limit=1 << 20):
        if self.source.is_dir():
            return (self.source / relative).read_text(encoding='utf-8', errors='replace')[:limit]
        if self._zip:
            with self._zip.open(relative) as f:
                return f.read(limit).decode('utf-8', errors='replace')
        return self.source.read_text(encoding='utf-8', errors='replace')[:limit]

    def pak(self, relative, size):
        """Entries of the PAK at `relative`."""
        if self.source.is_dir():
            return pak_entries(self.source / relative)
        if self._zip:
            if size > MAX_PAK_FROM_ZIP:
                return []
            if not self._temp:
                self._temp = Path(tempfile.mkdtemp(prefix='cnp-classify-'))
            target = self._temp / f'{len(list(self._temp.iterdir()))}.pak'
            with self._zip.open(relative) as src, target.open('wb') as out:
                shutil.copyfileobj(src, out, 1 << 20)
            try:
                return pak_entries(target)
            finally:
                target.unlink(missing_ok=True)
        return pak_entries(self.source)


def entry_signals(entries):
    """What a PAK's logical paths say: a set of signal names."""
    s = set()
    for e in entries:
        if e.startswith('outfits/') or 'actors_stripped/drivers/' in e or '/playable/' in e or 'characters!' in e:
            s.add('outfit')
        if e.endswith('characterlisting.igz') or e.endswith('loosedata/systemdata.igz'):
            s.add('registration')
        if 'vehicles/stickers' in e or 'vehicles!stickers' in e:
            s.add('sticker')
        if 'vehicles/colorschemes' in e or 'kartcolorscheme' in e:
            s.add('paint')
        if '_decals/' in e or 'decals!' in e:
            s.add('decal')
        if 'kartbase_wheel' in e or e.startswith('kartcustomization/') or '_wheel_' in e:
            s.add('wheels')
        if ('vehicles/kart' in e or 'vehicles!kart' in e) and (e.startswith('models/') or e.startswith('actors/')):
            s.add('body')
        if (e.startswith('ui/') or e.startswith('vsc/ui/') or 'guistandard' in e or e.startswith('fonts/')
                or e.endswith('guisystemdata.igz')):
            s.add('hud')
        if e.startswith(('sound_samples/', 'sound_streams/', 'sounds/')) or e.endswith(('.bnk', '.wem')):
            s.add('audio')
        if e.startswith('maps/') or e.endswith('octane_levelselect_proto.igz') or e.endswith('chunkinfos_pkg.igz'):
            s.add('level')
        if not e.startswith(('textures/', 'materialinstances/', 'packages/', 'sound_samples/',
                             'sound_streams/', 'sounds/', 'ui/', 'vsc/ui/', 'fonts/', 'outfits/',
                             'actors', 'models/', 'vfx/', 'anims/')):
            s.add('logic')
    return s


def nice_name(stem):
    """A readable default title from a file or folder name: "neo_bowser-city v1.2" -> "Neo Bowser City v1.2"."""
    text = re.sub(r'[_]+', ' ', stem).strip()
    text = re.sub(r'(?<=[a-z])-(?=[a-z])', ' ', text)
    words = [w if any(c.isupper() for c in w[1:]) or re.match(r'v?\d', w) else w[:1].upper() + w[1:]
             for w in text.split()]
    return ' '.join(words)[:80] or stem[:80]


def inspect(source, game=None, racers=None, archives=None, deep=True):
    """{source, name, category, label, tags, kart_parts, racers, tracks, files, size, has_code,
    lobby_safe, problems} for one mod input."""
    source = Path(source)
    racers = stock_racers(game) if racers is None else racers
    archives = stock_archives(game) if archives is None else archives
    result = {'source': source.name, 'name': nice_name(source.stem if source.is_file() else source.name),
              'category': 'other', 'label': label('other'), 'tags': [], 'kart_parts': [], 'racers': [],
              'tracks': [], 'replaces': [], 'files': 0, 'size': 0, 'has_code': False, 'lobby_safe': False,
              'problems': []}
    found = set()
    parts = set()
    new_racers, new_tracks = set(), set()
    try:
        if source.suffix.lower() == '.xml' and source.is_file():
            result.update(files=1, size=source.stat().st_size, has_code=True)
            found.add('patch')
            return finish(result, found, parts, new_racers, new_tracks)
        with Listing(source) as listing:
            result['files'] = len(listing.files)
            result['size'] = sum(size for _, size in listing.files)
            names = {path.lower(): (path, size) for path, size in listing.files}
            manifest = None
            for key in ('mod.json', 'track.json'):
                hit = next((p for p in names if p == key or p.endswith('/' + key)), None)
                if hit:
                    try:
                        data = json.loads(listing.read_text(names[hit][0]))
                    except (ValueError, OSError, KeyError) as error:
                        result['problems'].append(f'{key}: {error}')
                        continue
                    if key == 'track.json':
                        found.add('track')
                        if isinstance(data, dict):
                            if data.get('id'):
                                new_tracks.add(str(data['id']))
                            title = (data.get('names') or {}).get('en') if isinstance(data.get('names'), dict) else None
                            if title:
                                result['name'] = str(title)[:80]
                    else:
                        manifest = data if isinstance(data, dict) else None
            if manifest:
                if manifest.get('name'):
                    result['name'] = str(manifest['name'])[:80]
                if manifest.get('patches') or 'xml-patches' in (manifest.get('requiresCapabilities') or []):
                    result['has_code'] = True
            xml_files = [p for p in names if p.endswith('.xml')]
            if xml_files:
                result['has_code'] = True
            assets = 0
            for lower, (path, size) in names.items():
                base = lower.rsplit('/', 1)[-1]
                suffix = '.' + base.rsplit('.', 1)[-1] if '.' in base else ''
                if suffix in ASSET_SUFFIXES:
                    assets += 1
                if suffix != '.pak':
                    continue
                if UPDATE.match(base):
                    result['replaces'].append('archives/' + base)
                m = DRIVER.match(base)
                part = DRIVER_PART.match(base)
                level = LEVEL.match(base)
                if m and m.group(1) not in racers:
                    found.add('character')
                    new_racers.add('driver' + m.group(1))
                elif part and part.group(1) not in racers:
                    found.add('character')
                    new_racers.add('driver' + part.group(1))
                elif m or part:
                    found.add('skin')
                elif level and int(level.group(2)) not in STOCK_LEVELS and not level.group(4):
                    found.add('track')
                    new_tracks.add(f'{level.group(1)}{level.group(2)}_{level.group(3)}')
                elif WHEELS.match(base):
                    found.add('kart'); parts.add('wheels')
                elif DECALS.match(base):
                    found.add('kart'); parts.add('decal')
                elif base == 'stickers.pak':
                    found.add('kart'); parts.add('sticker')
                elif base == 'colorschemes.pak':
                    found.add('kart'); parts.add('paint')
                elif KART.match(base):
                    found.add('kart'); parts.add('body')
                signals = entry_signals(listing.pak(path, size)) if deep else set()
                for kart_part in ('sticker', 'paint', 'decal', 'wheels', 'body'):
                    if kart_part in signals:
                        found.add('kart'); parts.add(kart_part)
                if 'outfit' in signals and 'character' not in found:
                    found.add('skin')
                if 'registration' in signals and not new_racers and 'level' not in signals:
                    # A racer registration with no new driver archive: an existing racer's outfits.
                    found.add('skin')
                if 'level' in signals:
                    found.add('track')
                if 'hud' in signals:
                    found.add('hud')
                if 'audio' in signals and signals <= {'audio', 'logic'}:
                    found.add('audio')
            if not assets and result['has_code']:
                found.add('patch')
            # Loose game files outside archives (dvdroot-style folders).
            for lower in names:
                if lower.startswith(('ui/', 'dvdroot_ps4/ui/')):
                    found.add('hud')
                elif lower.startswith(('sound', 'dvdroot_ps4/sound')):
                    found.add('audio')
    except (OSError, ValueError, zipfile.BadZipFile, RuntimeError) as error:
        result['problems'].append(str(error))
    return finish(result, found, parts, new_racers, new_tracks)


def finish(result, found, parts, new_racers, new_tracks):
    category = next((c for c in PRECEDENCE if c in found), 'other')
    result['category'] = category
    result['label'] = label(category)
    # A racer's or a track's registration always carries menu art and sounds: not tags of their own.
    quiet = {'hud', 'audio'} if category in ('character', 'track') else set()
    result['tags'] = [c for c in PRECEDENCE if c in found and c != category and c not in quiet]
    if result['has_code'] and category != 'patch':
        result['tags'].append('code')
    result['kart_parts'] = [p for p in KART_PARTS if p in parts]
    if category == 'kart' and len(result['kart_parts']) == 1:
        result['label'] = KART_PARTS[result['kart_parts'][0]]
    result['racers'] = sorted(new_racers)
    result['tracks'] = sorted(new_tracks)
    result['lobby_safe'] = (category in LOBBY_SAFE and not result['has_code'] and 'track' not in found
                            and not result['problems'])
    return result


def conflicts(rows):
    """{source: [other sources]}: mods that would both replace the same whole update archive. Racer
    registrations are merged by the launcher (scripts/racer_registry.py), so two character mods never
    conflict; a track's or a HUD's update3.pak does with any other one."""
    owners = {}
    for row in rows:
        if row['category'] in ('character', 'skin') and not row['tracks']:
            continue
        for target in row.get('replaces', []):
            owners.setdefault(target, []).append(row['source'])
    out = {}
    for sources in owners.values():
        for source in sources:
            others = [s for s in sources if s != source]
            if others:
                out.setdefault(source, []).extend(o for o in others if o not in out.get(source, []))
    return out


def stamp(source):
    """What changes when a mod input changes (size and time of every file in a folder)."""
    source = Path(source)
    if source.is_dir():
        return [[f.relative_to(source).as_posix(), f.stat().st_size, int(f.stat().st_mtime)]
                for f in sorted(source.rglob('*')) if f.is_file()]
    st = source.stat()
    return [st.st_size, int(st.st_mtime)]


def scan(mods_dir, game=None, known_heroes='', deep=True, cache=None):
    """Every mod input in the mods folder, classified, in name order. cache: a JSON file keeping the
    results of unchanged inputs (reading a big ZIP's archives takes a while)."""
    mods_dir = Path(mods_dir)
    if not mods_dir.is_dir():
        return []
    racers = stock_racers(game, known_heroes)
    archives = stock_archives(game)
    key = json.dumps([sorted(racers), deep])
    kept = {}
    if cache:
        try:
            kept = json.loads(Path(cache).read_text(encoding='utf-8'))
        except (OSError, ValueError):
            kept = {}
        if kept.get('key') != key:
            kept = {}
    fresh = {'key': key, 'items': {}}
    out = []
    for source in sorted(mods_dir.iterdir(), key=lambda p: p.name.casefold()):
        if source.name.startswith('.') or source.name.lower() in SKIP or source.name.endswith(('.part', '.tmp')):
            continue
        if source.is_dir() or source.suffix.lower() in ('.zip', '.pak', '.xml'):
            try:
                mark = stamp(source)
            except OSError:
                mark = None
            old = kept.get('items', {}).get(source.name)
            row = old['row'] if old and mark is not None and old['stamp'] == mark else \
                inspect(source, game, racers, archives, deep)
            fresh['items'][source.name] = {'stamp': mark, 'row': row}
            out.append(row)
    if cache:
        try:
            Path(cache).parent.mkdir(parents=True, exist_ok=True)
            Path(cache).write_text(json.dumps(fresh), encoding='utf-8')
        except OSError:
            pass
    return out


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.split('\n\n')[0])
    parser.add_argument('mods', type=Path)
    parser.add_argument('--game', type=Path)
    parser.add_argument('--json', action='store_true')
    args = parser.parse_args(argv)
    rows = scan(args.mods, args.game)
    if args.json:
        print(json.dumps(rows, indent=1))
        return 0
    for row in rows:
        extra = ', '.join(row['tags'] + row['kart_parts'] + row['racers'] + row['tracks'])
        print(f"[{row['label']:>12}] {row['name']}  ({row['source']}){'  ' + extra if extra else ''}")
        for problem in row['problems']:
            print(f'               ! {problem}')
    return 0


if __name__ == '__main__':
    sys.exit(main())
